#ifdef PULSE_WINDOW_GLASS
#include "../ui/popup_glass_bridge.h"
#endif
#include "../ui/settings_page_ids.h"
#include "folder_look.h"
#include "../common/folder_card_pictures.h"
#include "extensions/native/command_contributions.h"
#include "theme_packs.h"
#include "shell_cache_readers.h"
#include "window_management_ui.h"
#include "app_hosted_edit.h"
#include "../ui/view_zoom.h"
#include "extensions/native/package_commands.h"
#include "extensions/manifest.h"
#include "../common/json_value.h"
#include "drive_eject_ui.h"
#include "pane_layout.h"
#include "layout_sources.h"
#include "../fs/drive_kind.h"
#include "group_selection_plan.h"
#include "quick_preview_navigation.h"
#include "quick_preview_gallery_model.h"
#include "tag_color_commands.h"
#include "picker_appearance.h"
#include "ui_layout.h"
#include "about_info.h"
#include "../common/json_utils.h"
#include "../common/utf8_file.h"
#include "git_ui.h"
#include "git_pack.h"
#include "mtime_hint_prefs.h"
#include "tag_ads_sync.h"
#include "tag_query.h"
#include "folder_alias.h"
#include "zip_compress_ui.h"
#include "keymap.h"
#include "../ui/ui_motion.h"
#include "../ui/ui_renderer.h"
#include "../ui/known_extensions.h"
#include <atomic>
#include "../ui/shortcut_help.h"
// app_commands.cpp — extracted from app_main.cpp.
#include "quick_access.h"
#include "app_column_view.h"
#include "../ui/toolbar_layout.h"
#include "../ui/command_icons.h"
#include "app_vfs_ops.h"
#include "app_internal.h"
#include "app_hover_preview.h"
#include "app_sidebar_refresh.h"
#include "favorites_bar.h"
#include "sidebar_visibility.h"
#include "tray_reveal.h"
#include "group_wheel_ui.h"
#include "text_diff.h"
#include "global_search_controller.h"
#include "../ui/lumatext_renderer.h"
#include "../ui/fluent_menu.h"
#include "../ui/drag_drop.h"
#include "../ui/file_operation_dialog.h"
#include "../ui/folder_picker_dialog.h"
#include "../ui/batch_rename_dialog.h"
#include "../ui/toolbar_picker.h"
#include "../ui/toolbar_pin_drag.h"
#include "../ui/advanced_search_dialog.h"
#include "../ui/quick_preview_window.h"
#include "../ui/typography.h"
#include "../ui/color_picker.h"
#include "../common/localization.h"
#include "../common/text_format.h"
#include "../common/path_utils.h"
#include "../common/diagnostics_exporter.h"
#include "snapshot_patch.h"
#include "tag_missing.h"
#include "tag_rules.h"
#include "entry_sort.h"
#include "media_columns_ui.h"
#include "details_column_menu.h"
#include "extension_columns_ui.h"
#include "session.h"
#include "theme_pack_apply.h"
#include "context_menu.h"
#include "actions/action_registry.h"
#include "ai_assistant.h"
#include "ai_assistant_chat.h"
#include "dup_finder.h"
#include "system_ctx_registry.h"
#include "new_menu_state.h"
#include "shell_verbs.h"
#include "toolbar_apps.h"
#include "toolbar_tools.h"
#include "toolbar_drag_geometry.h"
#include "toolbar_view_order.h"
#include "toolbar_selection.h"
#include "vertical_tabs.h"
#include "app_change_tracking.h"
#include "batch_rename.h"
#include "search_query.h"
#include <limits>
#include "link_resolve.h"
#include "resource.h"
#include "../ops/clipboard.h"
#include "portable_clipboard_workflow.h"
#include "arrival_select.h"
#include "../common/runtime_log.h"
#include "../ipc/ctx_menu_util.h"
#include "../fs/device_path.h"
#include "device_registry.h"
#include "shell_registry_watch.h"
#include "search_refresh_log.h"
#include "selection_caps.h"
#include "drive_verbs.h"
#include "drive_eject_prompt.h"
#include "cloud_roots.h"
#include "../fs/cloud_pin.h"
#include "../fs/cloud_state.h"
#include "bitlocker_unlock.h"
#include "../fs/bitlocker_volume.h"
#include "app_navigation.h"
#include "app_wall_hint.h"
#include "extension_store_ui.h"
#include "app_network_locations.h"
#include "app_network_page.h"
#include "app_messages.h"
#include "../ui/confirm_dialog.h"
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cwctype>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "pulse_version.h"

using namespace pulse;

namespace pulse {
app::ShellRegistryWatcher g_shell_watcher;
std::atomic<uint32_t> g_shell_seed_generation{0};

namespace {
// Menu-cache key prefix for phone items: their rows are the shell's, not the
// registry verbs of a local file with the same extension.
constexpr wchar_t kDeviceVerbKeyPrefix[] = L"device:";
// A phone's own row in This PC (one selected): the device's parsing name, so
// its menu is the shell's (导入图片和视频, 固定到"开始", 创建快捷方式) and 属性
// opens the device's sheet. Empty for anything else, the "no phone" tile and
// test phones (no shell item behind them).
std::wstring PcDeviceShellId(const app::Tab& tab, const std::vector<int>& indices) {
    if (!tab.current_path.empty() || !tab.snapshot || indices.size() != 1) return {};
    const int index = indices.front();
    if (index < 0 || index >= static_cast<int>(tab.EntryCount())) return {};
    const fs::DirEntry e = tab.EntryAt(static_cast<size_t>(index));
    if (!e.pc_device || (e.pc_device & fs::kPcDevicePlaceholder)) return {};
    const auto where = fs::ParseDevicePath(e.full_path);
    if (!where) return {};
    for (const auto& device : app::DeviceRegistry::Instance().Devices())
        if (device.key == where->device && device.id.starts_with(L"::")) return device.id;
    return {};
}
std::wstring TagLabel(l10n::StringId id, const std::wstring& name, size_t count = 0) {
    const auto& pattern = l10n::Get(id);
    const int length = _scwprintf(pattern.c_str(), name.c_str(), count);
    if (length < 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    swprintf_s(text.data(), text.size(), pattern.c_str(), name.c_str(), count);
    text.resize(static_cast<size_t>(length));
    return text;
}
} // namespace

bool BindPopupMenuGlass(AppState& s, ui::FluentMenu& menu, bool frame_material) {
#ifdef PULSE_WINDOW_GLASS
    const bool liquid = !s.safeMode && EffectiveWindowEffect(s.appPrefs) == ui::WindowEffect::LiquidGlass;
    const ui::WindowGlassSettings glass = ui::FrostedPopupGlassSettings(EffectiveWindowGlass(s.appPrefs));
    const bool optical = liquid && glass.menus && !ui::IsHighContrast() && ui::SystemAllowsPopupAcrylic();
    const bool live = optical && glass.rate != 0 && !ui::MainLiveGlass::IsBatteryStatic(glass.battery);
    if (live) ui::BindNativeMenuGlass(menu, glass, s.darkMode);
    else menu.SetNativeAcrylic(false);
    const bool translucent = live || (frame_material && optical && !s.renderer.ExternalGlassBackdrop());
    menu.SetGlassSurface(translucent);
    // Liquid glass replaces acrylic: without a lens (or the window frame to
    // sample) the menu takes the solid plate, never the old acrylic one.
    menu.SetSolidBackdrop(liquid && !translucent);
    return optical;
#else
    (void)s; (void)menu; (void)frame_material;
    return false;
#endif
}

bool EnsureMenu(AppState& s) {
    if (!s.menu) {
        s.menu = std::make_unique<ui::FluentMenu>();
        if (!s.menu->Create(s.hwnd, &s.compositor, s.scale)) {
            s.menu.reset();
            return false;
        }
    }
    s.menu->SetScale(s.scale);
#ifdef PULSE_WINDOW_GLASS
    const ui::WindowGlassSettings glass = ui::FrostedPopupGlassSettings(EffectiveWindowGlass(s.appPrefs));
    if (BindPopupMenuGlass(s, *s.menu, true)) {
        const bool live = glass.rate != 0 && !ui::MainLiveGlass::IsBatteryStatic(glass.battery);
        // Frosted menus use fixed theme ink at every level; there is no
        // reason to sample the screen just to update their foreground.
        s.menu->SetPopupInkProvider({});
        auto tracked_flyout = std::make_shared<bool>(false);
        s.menu->SetMaterialTracking([&s, glass, live, tracked_flyout](bool opening) {
            if (!opening) {
                s.menu->SetMaterialPainter({});
                if (*tracked_flyout) {
                    *tracked_flyout = false;
                    s.compositor.TrackFlyoutFrames(false);
                    if (s.renderer.ExternalGlassBackdrop() && !s.compositor.TrackingFlyoutFrames()) {
                        s.compositor.ForceFullFrame();
                        InvalidateRect(s.hwnd, nullptr, FALSE);
                    }
                }
                return;
            }
            // When 2-layer WindowGlassThread is active with native WUC live popups, skip
            // TrackFlyoutFrames(true) and RedrawWindow(RDW_UPDATENOW) (saves 8 MB frameCopy_
            // and synchronous full-window redraw on every right-click).
            if (live && s.renderer.ExternalGlassBackdrop()) {
                *tracked_flyout = false;
                s.menu->SetMaterialPainter({});
                return;
            }
            *tracked_flyout = true;
            s.compositor.TrackFlyoutFrames(true);
            s.uiDirty = true;
            RedrawWindow(s.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
            // Different levels still render the corresponding rectangle
            // of the frame as material, with no text-luma readback.
            using Levels = std::vector<std::unique_ptr<ui::MenuFlyoutGlass>>;
            s.menu->SetMaterialPainter([&s, glass, levels=std::make_shared<Levels>()](
                    ID2D1DeviceContext* dc, const D2D1_RECT_F& card, POINT popup, float radius, bool dark) {
                POINT origin{};
                if (!s.renderer.HasFlyoutBackdropPixels() || !ClientToScreen(s.hwnd, &origin)) return false;
                RECT screen{popup.x + LONG(std::floor(card.left)), popup.y + LONG(std::floor(card.top)),
                            popup.x + LONG(std::ceil(card.right)), popup.y + LONG(std::ceil(card.bottom))};
                const HWND popup_window = s.menu->MaterialWindow();
                const HWND menu_root = s.menu->MaterialLevel() ? GetWindow(popup_window, GW_OWNER) : nullptr;
                if (ui::Compositor::FrameSourceUnder(popup_window, screen, menu_root) != &s.compositor) return false;
                const auto depth = s.menu->MaterialLevel();
                if (depth >= levels->size()) levels->resize(depth + 1);
                auto& material = (*levels)[depth];
                if (!material) material = std::make_unique<ui::MenuFlyoutGlass>();
                bool unused_ink{};
                return material->Draw(dc, s.compositor.GlassSourceDevice(), s.compositor.FrameCopy(),
                    s.compositor.FrameCopySerial(), origin, popup, card, radius, s.menu->Scale(), dark, glass,
                    unused_ink, 1.0f, nullptr, /*sample_ink=*/false);
            });
        });
    } else {
        s.menu->SetGlassSurface(false);
        s.menu->SetPopupInkProvider({});
        s.menu->SetMaterialTracking({});
    }
#endif
    s.menu->SetTheme(s.darkMode, s.accentColor);
    s.menu->SetRowHeightDip(static_cast<float>(app::MenuRowHeightDip(
        app::EffectiveRowHeightDip(s.appPrefs.row_height, s.appPrefs.ui_font_scale))));
    return true;
}

void CopySelectedPath(AppState& s) {
    if(DeferContentSelection(s,[=](AppState& v){CopySelectedPath(v);})) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::vector<std::wstring> paths = SelectedFullPaths(*tab);
    if (paths.empty()) return;
    std::wstring text;
    for (size_t i = 0; i < paths.size(); ++i) {
        if (i) text += L"\r\n";
        text += fs::IsDevicePath(paths[i]) ? DeviceFriendlyPath(paths[i]) : ClipboardPath(paths[i]);
    }
    ops::WriteClipboardText(text);
}

// Creates "新建文件夹"/"新建文本文档.txt" via the ops layer, then (on the next
// snapshot) selects it and enters the rename overlay.
// 新建文件夹 in a writable phone folder: named apart from the rows listed,
// made by Explorer's engine, then renamed in place like a local one (the
// completion names its pulse:device: path). A phone takes no empty files.
static void CreateDeviceFolder(AppState& s, app::Tab& tab) {
    auto& devices = app::DeviceRegistry::Instance();
    if (!devices.FolderWritable(tab.current_path)) return;
    const std::wstring parent_id = devices.FolderShellId(tab.current_path);
    if (parent_id.empty()) return;
    const std::wstring base = l10n::Get(l10n::StringId::NewFolder).c_str();
    const auto taken = [&](const std::wstring& name) {
        for (size_t i = 0; i < tab.EntryCount(); ++i)
            if (_wcsicmp(tab.EntryAt(i).name.c_str(), name.c_str()) == 0) return true;
        return false;
    };
    std::wstring name = base;
    for (unsigned index = 2; taken(name) && index < 10000; ++index)
        name = base + L" (" + std::to_wstring(index) + L")";
    ops::OpRequest req;
    req.type = ops::OpType::CreateFolder;
    req.dest_dir = parent_id;
    req.new_name = name;
    req.refresh_directories.push_back(tab.current_path);
    const auto task_id = s.ops.Submit(std::move(req));
    app::QueueCreateRenameIntent(tab.create_rename_intents, task_id, tab.current_path, tab.view_generation);
}

void CreateNewItem(AppState& s, bool folder) {
    app::Tab* tab = ActiveTab(s);
    if (folder && IsDeviceTab(tab)) {
        CreateDeviceFolder(s, *tab);
        return;
    }
    if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) || tab->net_readonly ||
        app::IsUncServerRoot(tab->current_path))
        return;
    // 自定义工具栏 "remember the last type": the New button follows what was made last.
    if (s.appPrefs.toolbar_last_new != (folder ? 0 : 1)) {
        s.appPrefs.toolbar_last_new = folder ? 0 : 1;
        if (!s.isolatedTest) s.appPrefs.SaveAsync();
    }
    std::wstring name = folder ? std::wstring(l10n::Get(l10n::StringId::NewFolder))
        : std::wstring(l10n::Get(l10n::StringId::NewTextDocument)) + L".txt";
    std::wstring full = tab->current_path;
    if (!full.ends_with(L"\\")) full += L"\\";
    full += name;
    ops::OpRequest req;
    req.type = folder ? ops::OpType::CreateFolder : ops::OpType::CreateTextFile;
    req.collision_policy = ops::CollisionPolicy::KeepBoth;
    req.sources.push_back(full);
    const auto task_id = s.ops.Submit(std::move(req));
    app::QueueCreateRenameIntent(tab->create_rename_intents, task_id,
        tab->current_path, tab->view_generation);
}

namespace {
bool CanCreateHere(const app::Tab* tab) {
    return tab && !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path) && !tab->net_readonly &&
        !app::IsUncServerRoot(tab->current_path);  // \\server lists shares, not files
}

// Paste also reaches a phone folder (the shell host drops the clipboard on it).
bool CanPasteHere(const app::Tab* tab) {
    return CanCreateHere(tab) ||
        (IsDeviceTab(tab) && app::DeviceRegistry::Instance().FolderWritable(tab->current_path));
}

std::wstring JoinChild(std::wstring dir, const std::wstring& name) {
    if (!dir.ends_with(L"\\")) dir += L"\\";
    return dir + name;
}
} // namespace

// "新建 <type>.<ext>" from a template / data / nothing, then rename in place —
// the same ops path and rename intent as 新建文本文档.
void CreateNewFileItem(AppState& s, const std::wstring& stem, const std::wstring& ext,
                       std::wstring template_file, std::vector<uint8_t> data) {
    app::Tab* tab = ActiveTab(s);
    if (!CanCreateHere(tab)) return;
    ops::OpRequest req;
    req.type = ops::OpType::CreateTextFile;
    req.collision_policy = ops::CollisionPolicy::KeepBoth;
    req.sources.push_back(JoinChild(tab->current_path, stem + ext));
    req.template_file = std::move(template_file);
    req.template_data = std::move(data);
    const auto task_id = s.ops.Submit(std::move(req));
    app::QueueCreateRenameIntent(tab->create_rename_intents, task_id,
        tab->current_path, tab->view_generation);
}

void CreateNewMarkdown(AppState& s) {
    CreateNewFileItem(s, TagLabel(l10n::StringId::NewItemNamed, l10n::Get(l10n::StringId::MarkdownDocument)),
                      L".md", {}, {});
}

namespace {
// Selected rows that are real items of this folder (not change-history rows).
std::vector<int> GroupableSelection(const app::Tab& tab) {
    std::vector<int> rows;
    if (!tab.snapshot) return rows;
    for (int index : tab.SelectedIndices()) {
        if (index < 0 || index >= static_cast<int>(tab.EntryCount())) continue;
        if (tab.EntryAt(static_cast<size_t>(index)).change_record_only) continue;
        rows.push_back(index);
    }
    return rows;
}

bool CanGroupSelection(const app::Tab* tab) {
    if (!CanCreateHere(tab) || IsRecycleTab(tab)) return false;
    std::vector<std::wstring> sources;
    for (int index : GroupableSelection(*tab)) sources.push_back(EntryFullPath(*tab, index));
    return app::GroupSelectionParent(sources).has_value();
}

// Only plain folders dissolve: emptying a junction or symlink would move the
// items out of the folder it points at.
bool CanDissolveSelection(const app::Tab* tab) {
    if (!CanCreateHere(tab) || IsRecycleTab(tab)) return false;
    const std::vector<int> rows = GroupableSelection(*tab);
    if (rows.empty() || rows.size() != tab->SelectedIndices().size()) return false;
    for (int index : rows) {
        const fs::DirEntry& e = tab->EntryAt(static_cast<size_t>(index));
        if (!e.is_dir || e.is_reparse) return false;
    }
    return true;
}

// Ties the operations of one menu action into one undo step.
uint64_t NewUndoGroup() {
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    return (static_cast<uint64_t>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
}

// Names directly inside dir; false when it cannot be listed.
bool ListFolderChildren(const std::wstring& dir, std::vector<std::wstring>& names) {
    names.clear();
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = JoinChild(dir, L"*");
    HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
                                   nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        if (std::wcscmp(data.cFileName, L".") != 0 && std::wcscmp(data.cFileName, L"..") != 0)
            names.emplace_back(data.cFileName);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return true;
}
} // namespace

// 合并到文件夹 (macOS "New Folder with Selection"): a new folder beside the
// selection, the selection moved into it, then its name is edited in place.
// Undo takes the items back out (and, one step later, the folder away).
void GroupSelectionIntoFolder(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!CanGroupSelection(tab)) return;
    std::vector<std::wstring> sources;
    for (int index : GroupableSelection(*tab)) sources.push_back(EntryFullPath(*tab, index));
    const auto plan = app::PlanGroupSelection(sources, [](const std::wstring& parent) {
        return app::UniqueChildName(parent, l10n::Get(l10n::StringId::NewFolder), L"");
    });
    if (!plan) return;
    const std::wstring& folder = plan->destination;
    const uint64_t group = NewUndoGroup();
    const std::wstring label = l10n::Get(l10n::StringId::NewFolderWithSelection).c_str();
    ops::OpRequest create;
    create.type = ops::OpType::CreateFolder;
    create.sources.push_back(folder);
    create.undo_group = group;
    create.undo_label = label;
    s.ops.Submit(std::move(create));
    // Operations run one at a time, so the move starts after the folder exists.
    ops::OpRequest move;
    move.type = ops::OpType::Move;
    move.sources = std::move(sources);
    move.dest_dir = folder;
    move.collision_policy = ops::CollisionPolicy::KeepBoth;
    move.undo_group = group;
    move.undo_label = label;
    const auto move_id = s.ops.Submit(std::move(move));
    s.groupRenameFolder = folder;
    s.groupRenameUndo = group;
    app::QueueCreateRenameIntent(tab->create_rename_intents, move_id,
        tab->current_path, tab->view_generation, plan->parent);
}

// 解散文件夹: each selected folder's contents move up into this folder (a
// clashing name becomes "name (2)"), then the emptied folder goes to the
// Recycle Bin. Unwrapping X\X first renames the outer X out of the way, so the
// inner one keeps the name. Undo restores the folder, then moves items back.
void DissolveSelectedFolders(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!CanDissolveSelection(tab)) return;
    std::vector<std::wstring> folders;
    for (int index : GroupableSelection(*tab)) folders.push_back(EntryFullPath(*tab, index));
    DissolveFolders(s, *tab, folders, NewUndoGroup(), l10n::Get(l10n::StringId::UngroupFolder).c_str());
}

// Each folder's items move up into its parent; when that is tab's folder they
// are selected there. The assistant's file.dissolve passes its own undo group
// and label (P4c) and waits for the returned tasks.
std::vector<uint64_t> DissolveFolders(AppState& s, app::Tab& tab_ref, const std::vector<std::wstring>& folders,
                                      uint64_t group, const std::wstring& label) {
    app::Tab* tab = &tab_ref;
    std::vector<uint64_t> tasks;
    std::vector<std::wstring> select;
    std::vector<std::wstring> children;
    bool in_tab = false;
    for (const std::wstring& folder : folders) {
        // Each folder's own parent (the assistant's items need not be in tab).
        const size_t cut = folder.find_last_of(L"\\/");
        if (cut == std::wstring::npos) continue;
        std::wstring parent = folder.substr(0, cut);
        if (parent.size() == 2 && parent[1] == L':') parent += L'\\';
        const bool here = _wcsicmp(parent.c_str(), tab->current_path.c_str()) == 0;
        in_tab = in_tab || here;
        if (!ListFolderChildren(folder, children)) continue;
        if (children.empty()) {
            ops::OpRequest recycle;
            recycle.type = ops::OpType::RecycleDelete;
            recycle.sources.push_back(folder);
            recycle.undo_group = group;
            recycle.undo_label = label;
            const auto recycle_id = s.ops.Submit(std::move(recycle));
            tasks.push_back(recycle_id);
            s.dissolveSteps.push_back({recycle_id, parent});
            continue;
        }
        const size_t slash = folder.find_last_of(L"\\/");
        const std::wstring leaf = slash == std::wstring::npos ? folder : folder.substr(slash + 1);
        std::wstring container = folder;
        const bool clash = std::any_of(children.begin(), children.end(), [&](const std::wstring& name) {
            return _wcsicmp(name.c_str(), leaf.c_str()) == 0;
        });
        if (clash) {
            const std::wstring aside = app::UniqueChildName(parent, leaf, L"");
            ops::OpRequest rename;
            rename.type = ops::OpType::Rename;
            rename.sources.push_back(folder);
            rename.new_name = aside;
            rename.undo_group = group;
            rename.undo_label = label;
            tasks.push_back(s.ops.Submit(std::move(rename)));
            container = JoinChild(parent, aside);
        }
        ops::OpRequest move;
        move.type = ops::OpType::Move;
        for (const auto& name : children) {
            move.sources.push_back(JoinChild(container, name));
            if (here) select.push_back(name);
        }
        move.dest_dir = parent;
        move.collision_policy = ops::CollisionPolicy::KeepBoth;
        move.undo_group = group;
        move.undo_label = label;
        tasks.push_back(s.ops.Submit(std::move(move)));
        // Queued with the move so one undo always sees the whole action; a
        // child that could not move out keeps its folder.
        ops::OpRequest recycle;
        recycle.type = ops::OpType::RecycleDelete;
        recycle.sources.push_back(container);
        recycle.only_if_empty = true;
        recycle.undo_group = group;
        recycle.undo_label = label;
        const auto recycle_id = s.ops.Submit(std::move(recycle));
        tasks.push_back(recycle_id);
        s.dissolveSteps.push_back({recycle_id, parent});
    }
    if (in_tab && !select.empty()) {
        tab->pending_selected_name = select.front();
        tab->pending_selected_names = std::move(select);
        tab->pending_selection_revision = tab->selection_revision;
    }
    return tasks;
}

void QueueTagAds(AppState& s, std::vector<app::TagAdsUpdate> updates) {
    const HWND notify = ServiceWindow(s);
    // Startup / background retries pass an empty batch: they may update or clear an
    // existing sync banner, but must not pop up a new banner unprompted.
    const bool allow_new_banner = !updates.empty();
    app::QueueTagAdsDrain(std::move(updates), [&worker = s.worker](std::function<void()> task) {
        worker.EnqueueSerialIo(std::move(task));
    }, [notify, allow_new_banner](std::vector<app::TagAdsFailure> failures) {
        static std::atomic<uint64_t> revision{0};
        auto result = std::make_unique<app::TagAdsResult>();
        result->failures = std::move(failures);
        result->revision = ++revision;
        result->allow_new_banner = allow_new_banner;
        if (notify && PostMessageW(notify, WM_TAG_ADS_WARNING, 0,
                reinterpret_cast<LPARAM>(result.get()))) result.release();
    });
}

std::vector<app::TagAdsUpdate> BuildTagAdsUpdates(
        const app::PlacesCatalog& places, const std::vector<std::wstring>& paths,
        bool include_descendants) {
    std::vector<app::TagAdsUpdate> updates;
    std::unordered_set<std::wstring> seen;
    std::vector<std::wstring> candidates = paths;
    if (include_descendants)
        for (auto& assigned : places.TaggedPathsUnder(paths)) candidates.push_back(std::move(assigned));
    updates.reserve(candidates.size());
    for (const auto& path : candidates) {
        const std::wstring key = TagDiscoveryKey(path);
        if (key.empty() || !seen.insert(key).second) continue;
        app::TagAdsUpdate update;
        update.path = path;
        for (int index : places.TagsForPath(path)) {
            if (index < 0 || index >= static_cast<int>(places.tags.size())) continue;
            const auto& tag = places.tags[static_cast<size_t>(index)];
            update.tag_names.push_back(tag.name);
            update.tags.push_back({ tag.id, tag.name, tag.rgb });
        }
        updates.push_back(std::move(update));
    }
    return updates;
}

bool ToggleTagForSelection(AppState& s, const app::TagId& tag_id,
                                  const std::vector<std::wstring>& paths) {
    if (tag_id.empty() || paths.empty()) return false;
    if (const app::Tab* tab = ActiveTab(s); tab && tab->SelectedCount() > 0 &&
        SelectedFullPaths(*tab) == paths && !app::ComputeSelectionCaps(*tab, &s.places).tags)
        return false;
    const bool add = s.places.GetSelectionState(tag_id, paths) != app::TagSelectionState::All;
    std::vector<app::TagAdsUpdate> updates;
    if (!s.places.SetTagsBatch(tag_id, paths, add, &updates)) return false;
    QueueTagAds(s, std::move(updates));
    if (add) {
        // The tag panel's 最近用过: newest first, five at most.
        auto& recent = s.appPrefs.recent_tags;
        std::erase(recent, tag_id);
        recent.insert(recent.begin(), tag_id);
        if (recent.size() > 5) recent.resize(5);
        s.appPrefs.Save();
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

bool ClearTagsForSelection(AppState& s, const std::vector<std::wstring>& paths) {
    if (paths.empty()) return false;
    if (const app::Tab* tab = ActiveTab(s); tab && tab->SelectedCount() > 0 &&
        SelectedFullPaths(*tab) == paths && !app::ComputeSelectionCaps(*tab, &s.places).tags)
        return false;
    std::vector<app::TagId> present;
    for (const auto& path : paths) {
        for (int index : s.places.TagsForPath(path)) {
            const app::TagId& id = s.places.tags[static_cast<size_t>(index)].id;
            if (std::find(present.begin(), present.end(), id) == present.end()) present.push_back(id);
        }
    }
    std::vector<app::TagAdsUpdate> updates;
    bool changed = false;
    for (const auto& id : present) changed |= s.places.SetTagsBatch(id, paths, false, &updates);
    if (!changed) return false;
    QueueTagAds(s, std::move(updates));
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

// Finder-style tag colors: the seven defaults plus any custom colors the
// user added through the color dialog (persisted in app prefs, shown last).
std::vector<uint32_t>& TagColorPalette(AppState& s) {
    static std::vector<uint32_t> palette;
    if (palette.empty()) {
        palette = { 0xEF4444, 0xF59E0B, 0xEAB308, 0x22C55E, 0x3B82F6, 0xA855F7,
                    0x94A3B8 };
        for (uint32_t c : s.appPrefs.custom_tag_colors) {
            if (std::find(palette.begin(), palette.end(), c) == palette.end())
                palette.push_back(c);
        }
    }
    return palette;
}

// Keeps the eight most recent custom colors.
void AppendCustomTagColor(AppState& s, uint32_t rgb) {
    constexpr size_t kMaxCustomTagColors = 8;
    std::vector<uint32_t>& palette = TagColorPalette(s);
    if (std::find(palette.begin(), palette.end(), rgb) != palette.end()) return;
    auto& custom = s.appPrefs.custom_tag_colors;
    custom.push_back(rgb);
    if (custom.size() > kMaxCustomTagColors)
        custom.erase(custom.begin(), custom.end() - static_cast<std::ptrdiff_t>(kMaxCustomTagColors));
    palette.clear();
    TagColorPalette(s);
    s.appPrefs.Save();
}

void ShowTagPicker(AppState& s, POINT screen_pt, const std::vector<std::wstring>* paths_override) {
    if (!paths_override &&
        DeferContentSelection(s,[=](AppState& v){ShowTagPicker(v,screen_pt);})) return;
    if (!paths_override) {
        const app::Tab* tab = ActiveTab(s);
        if (tab && tab->SelectedCount() > 0 && !app::ComputeSelectionCaps(*tab, &s.places).tags) return;
    }
    if (!EnsureMenu(s)) return;
    const std::vector<std::wstring> paths = paths_override ? *paths_override
        : ActiveTab(s) ? SelectedFullPaths(*ActiveTab(s)) : std::vector<std::wstring>{};
    constexpr int kTagPickerBase = 20000;
    constexpr int kCreateTag = app::kCreateTagCommand;
    // The tag panel (pulse_tag_redesign §6): "给 3 项打标签"; typing filters
    // and, without an exact match, offers 新建 first; otherwise 最近用过 →
    // 常用 (1-9, also typed into the empty filter) → each group. Each row is
    // three-state, a partial one showing "2/3".
    auto rebuild = [&s, &paths](const std::wstring& query) {
        std::vector<ui::FluentMenuItem> items;
        std::wstring needle = query;
        for (auto& c : needle) c = static_cast<wchar_t>(std::towlower(c));
        std::vector<int> counts(s.places.tags.size(), 0);
        for (const auto& path : paths) {
            for (int index : s.places.TagsForPath(path)) {
                if (index >= 0 && static_cast<size_t>(index) < counts.size()) ++counts[static_cast<size_t>(index)];
            }
        }
        const int total = static_cast<int>(paths.size());
        auto row = [&](int i) {
            const auto& tag = s.places.tags[static_cast<size_t>(i)];
            ui::FluentMenuItem item;
            item.command = kTagPickerBase + i;
            item.text = tag.name;
            item.has_swatch = true;
            item.swatch_color = ui::HexColor(tag.rgb);
            const int count = counts[static_cast<size_t>(i)];
            item.checked = total > 0 && count == total;
            item.mixed = count > 0 && count < total;
            if (item.mixed) item.shortcut = std::to_wstring(count) + L"/" + std::to_wstring(total);
            if (tag.favorite > 0) {
                if (!item.shortcut.empty()) item.shortcut += L"   ";
                item.shortcut += std::to_wstring(tag.favorite);
            }
            return item;
        };
        auto heading = [&items](const std::wstring& text) {
            if (!items.empty()) items.back().separator_after = true;
            ui::FluentMenuItem item;
            item.text = text;
            item.enabled = false;
            item.secondary = true;
            items.push_back(std::move(item));
        };
        if (total > 0) heading(TagLabel(l10n::StringId::TagPanelHeaderFormat, std::to_wstring(total)));
        if (!needle.empty()) {
            bool exact = false;
            std::vector<ui::FluentMenuItem> matches;
            for (int i = 0; i < static_cast<int>(s.places.tags.size()); ++i) {
                std::wstring lower = s.places.tags[static_cast<size_t>(i)].name;
                for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
                if (lower.find(needle) == std::wstring::npos) continue;
                exact = exact || lower == needle;
                matches.push_back(row(i));
            }
            if (!items.empty()) items.back().separator_after = true;
            if (!exact) {
                ui::FluentMenuItem create;
                create.command = kCreateTag;
                create.text = TagLabel(l10n::StringId::TagCreateFormat, query);
                create.glyph = L"\xE710";
                create.separator_after = !matches.empty();
                items.push_back(std::move(create));
            }
            items.insert(items.end(), std::make_move_iterator(matches.begin()),
                         std::make_move_iterator(matches.end()));
            return items;
        }
        std::vector<char> shown(s.places.tags.size(), 0);
        bool recent_heading = false;
        for (const auto& id : s.appPrefs.recent_tags) {
            const int i = s.places.FindTagIndex(id);
            if (i < 0 || shown[static_cast<size_t>(i)]) continue;
            if (!recent_heading) heading(l10n::Get(l10n::StringId::TagPanelRecent));
            recent_heading = true;
            shown[static_cast<size_t>(i)] = 1;
            items.push_back(row(i));
        }
        bool favorite_heading = false;
        for (int slot = 1; slot <= app::kMaxFavoriteTags; ++slot) {
            const int i = s.places.FavoriteTagIndex(slot);
            if (i < 0 || shown[static_cast<size_t>(i)]) continue;
            if (!favorite_heading) heading(l10n::Get(l10n::StringId::TagPanelFavorites));
            favorite_heading = true;
            shown[static_cast<size_t>(i)] = 1;
            items.push_back(row(i));
        }
        // The rest under their groups, the ungrouped ones last.
        std::vector<std::wstring> groups;
        for (const auto& group : s.places.tag_groups) groups.push_back(group.id);
        groups.push_back(std::wstring{});
        for (const auto& group_id : groups) {
            bool group_heading = false;
            for (int i = 0; i < static_cast<int>(s.places.tags.size()); ++i) {
                if (shown[static_cast<size_t>(i)] ||
                    s.places.TagGroupOf(s.places.tags[static_cast<size_t>(i)]) != group_id) continue;
                if (!group_heading && (recent_heading || favorite_heading || !s.places.tag_groups.empty())) {
                    const app::TagGroup* group = group_id.empty() ? nullptr : s.places.FindTagGroup(group_id);
                    heading(group ? group->name : l10n::Get(l10n::StringId::TagUngrouped));
                }
                group_heading = true;
                shown[static_cast<size_t>(i)] = 1;
                items.push_back(row(i));
            }
        }
        return items;
    };
    for (;;) {
        s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TagSearchHint));
        s.menu->SetFilterMinWidth(300.0f);
        std::vector<std::pair<wchar_t, int>> digit_keys;
        for (int slot = 1; slot <= app::kMaxFavoriteTags; ++slot) {
            const int index = s.places.FavoriteTagIndex(slot);
            if (index >= 0) digit_keys.emplace_back(static_cast<wchar_t>(L'0' + slot), kTagPickerBase + index);
        }
        s.menu->SetEmptyFilterKeys(std::move(digit_keys));
        int command = s.menu->TrackPopup(screen_pt, rebuild(L""), rebuild);
        const std::wstring query = s.menu->LastFilterQuery();
        if (command == app::CmdNone) {
            // Enter with no highlighted row commits the typed name: toggle an
            // exact match, otherwise fall through to the create branch.
            if (!s.menu->LastFilterCommitted() || query.empty()) break;
            command = kCreateTag;
            std::wstring lower = query;
            for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
            for (int i = 0; i < static_cast<int>(s.places.tags.size()); ++i) {
                std::wstring name = s.places.tags[static_cast<size_t>(i)].name;
                for (auto& c : name) c = static_cast<wchar_t>(std::towlower(c));
                if (name == lower) { command = kTagPickerBase + i; break; }
            }
        }

        app::TagId tag_id;
        if (command == kCreateTag) {
            const std::vector<uint32_t>& palette = TagColorPalette(s);
            tag_id = s.places.CreateTag(query,
                palette[s.places.tags.size() % palette.size()]);
        } else if (command >= kTagPickerBase &&
                   command < kTagPickerBase + static_cast<int>(s.places.tags.size())) {
            tag_id = s.places.tags[static_cast<size_t>(command - kTagPickerBase)].id;
        }
        if (!tag_id.empty()) ToggleTagForSelection(s, tag_id, paths);
    }
    s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TabMenuSearch));
}

// Hands the files to the shell's "Send to > Compressed (zipped) folder"
// target; Windows names the archive after the first item and writes it next
// to it, with its own progress UI.
static bool ZipViaShell(const std::vector<std::wstring>& paths) {
    PWSTR sendto = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_SendTo, 0, nullptr, &sendto)) || !sendto) return false;
    const std::wstring dir = sendto;
    CoTaskMemFree(sendto);
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dir + L"\\*.ZFSendToTarget").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return false;
    const std::wstring target = dir + L"\\" + fd.cFileName;
    FindClose(find);
    IShellItem* item = nullptr;
    if (FAILED(SHCreateItemFromParsingName(target.c_str(), nullptr, IID_PPV_ARGS(&item)))) return false;
    IDropTarget* drop = nullptr;
    const HRESULT hr = item->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(&drop));
    item->Release();
    if (FAILED(hr) || !drop) return false;
    ui::FileDataObject* data = ui::FileDataObject::Create(paths);
    bool ok = false;
    if (data) {
        POINTL pt{ 0, 0 };
        DWORD effect = DROPEFFECT_COPY;
        if (SUCCEEDED(drop->DragEnter(data, MK_LBUTTON, pt, &effect)) && effect != DROPEFFECT_NONE) {
            effect = DROPEFFECT_COPY;
            ok = SUCCEEDED(drop->Drop(data, MK_LBUTTON, pt, &effect));
        } else {
            drop->DragLeave();
        }
        data->Release();
    }
    drop->Release();
    return ok;
}

void TrayFindStale(AppState& s) {
    for (const auto& batch : s.tray.batches()) {
        for (const auto& item : batch.items) {
            if (item.exists) continue;
            const size_t slash = item.path.find_last_of(L"\\/");
            const std::wstring name = slash == std::wstring::npos ? item.path : item.path.substr(slash + 1);
            if (name.empty()) continue;
            app::AdvancedSearchSpec spec = app::ParseSearchQuery(name);
            spec.location = app::LocationScope::Indexed;
            spec.current_folder.clear();
            spec.custom_folder.clear();
            NavigateTo(s, app::MakeSearchPath(app::CompileSearchQuery(spec)));
            return;
        }
    }
}

void TrayRemoveStale(AppState& s) {
    if (s.tray.RemoveMissing() > 0) SpawnTrayPuffs(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void TrayToggleCompare(AppState& s) {
    s.trayCompare = !s.trayCompare;
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

static int CompareFileBytes(const std::wstring& a, const std::wstring& b) {
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE ha = CreateFileW(a.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                            FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    HANDLE hb = CreateFileW(b.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                            FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    int result = 4;
    if (ha != INVALID_HANDLE_VALUE && hb != INVALID_HANDLE_VALUE) {
        constexpr DWORD kChunk = 1u << 20;
        std::vector<char> ba(kChunk), bb(kChunk);
        for (;;) {
            DWORD ra = 0, rb = 0;
            if (!ReadFile(ha, ba.data(), kChunk, &ra, nullptr) ||
                !ReadFile(hb, bb.data(), kChunk, &rb, nullptr)) {
                result = 4;
                break;
            }
            if (ra != rb || std::memcmp(ba.data(), bb.data(), ra) != 0) {
                result = 3;
                break;
            }
            if (ra == 0) {
                result = 2;
                break;
            }
        }
    }
    if (ha != INVALID_HANDLE_VALUE) CloseHandle(ha);
    if (hb != INVALID_HANDLE_VALUE) CloseHandle(hb);
    return result;
}

// The pair the compare views show: the two checked items of the open view,
// else the whole tray when it holds exactly two.
static std::vector<std::wstring> TrayComparePaths(const AppState& s) {
    std::vector<std::wstring> paths;
    if (s.trayView.compare && s.trayView.checked.size() == 2) {
        for (const uint64_t id : s.trayView.checked)
            for (const auto& batch : s.tray.batches())
                for (const auto& item : batch.items)
                    if (item.id == id) paths.push_back(item.path);
        return paths;
    }
    for (const auto& batch : s.tray.batches())
        for (const auto& item : batch.items) paths.push_back(item.path);
    return paths;
}

void TrayStartContentCompare(AppState& s) {
    const std::vector<std::wstring> paths = TrayComparePaths(s);
    if (paths.size() != 2) return;
    auto job = std::make_shared<TrayCompareJob>();
    job->a = paths[0];
    job->b = paths[1];
    s.trayCmpJob = job;
    const HWND hwnd = s.hwnd;
    std::thread([job, hwnd] {
        job->state.store(CompareFileBytes(job->a, job->b));
        InvalidateRect(hwnd, nullptr, FALSE);
    }).detach();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void TrayOpenTextDiff(AppState& s) {
    const std::vector<std::wstring> paths = TrayComparePaths(s);
    if (paths.size() != 2) return;
    if (!s.textDiff) s.textDiff = std::make_unique<ui::TextDiffWindow>();
    s.textDiff->Show(s.hwnd, paths[0], paths[1], s.darkMode, s.accentColor);
}

// Shelf ⋯ menu; also the tray's
// right-click menu. ZIP and rename are shelf buttons now.
void ShowTrayBatchMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    const std::vector<std::wstring> paths = TrayLivePaths(s);
    enum { kTag = 1, kCopyPaths, kOpenAll, kReveal, kClear, kDiff };
    std::vector<ui::FluentMenuItem> items;
    auto add = [&](int cmd, l10n::StringId id, const wchar_t* glyph, bool enabled, bool sep) {
        ui::FluentMenuItem item;
        item.command = cmd;
        item.text = l10n::Get(id);
        item.glyph = glyph;
        item.enabled = enabled;
        item.separator_after = sep;
        items.push_back(std::move(item));
    };
    const bool any = !paths.empty();
    size_t staged = 0;
    for (const auto& batch : s.tray.batches()) staged += batch.items.size();
    const bool two_text = paths.size() == 2 && staged == 2 &&
                          diff::ProbeLooksText(paths[0]) && diff::ProbeLooksText(paths[1]);
    add(kCopyPaths, l10n::StringId::TrayMenuCopyPaths, L"\xE8C8", any, false);
    add(kTag, l10n::StringId::TrayMenuTag, L"\xE8EC", any, false);
    add(kOpenAll, l10n::StringId::TrayMenuOpenAll, L"\xE8E5", any, false);
    add(kReveal, l10n::StringId::TrayMenuReveal, L"\xE838", any, false);
    add(kDiff, l10n::StringId::TrayCompareTwo, L"\xE8AB", two_text, true);
    add(kClear, l10n::StringId::TrayMenuClear, L"\xE74D", !s.tray.batches().empty(), false);
    // The tooltip would otherwise linger under the menu.
    s.tooltipText.clear();
    s.hoverSince = 0;
    s.hoverRegion = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    UpdateWindow(s.hwnd);
    s.menu->SetTheme(s.darkMode, s.accentColor);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(items));
    switch (cmd) {
    case kDiff:
        TrayOpenTextDiff(s);
        break;
    case kTag:
        ShowTagPicker(s, screen_pt, &paths);
        break;
    case kCopyPaths: {
        std::wstring text;
        for (const auto& p : paths) {
            if (!text.empty()) text += L"\r\n";
            text += ClipboardPath(p);
        }
        ops::WriteClipboardText(text);
        break;
    }
    case kOpenAll: {
        if (paths.size() > 10) {
            ui::ConfirmDialogSpec spec;
            spec.title = l10n::Get(l10n::StringId::TrayMenuOpenAll);
            spec.message = l10n::Get(l10n::StringId::TrayOpenAllConfirm);
            const size_t at = spec.message.find(L"{n}");
            if (at != std::wstring::npos) spec.message.replace(at, 3, std::to_wstring(paths.size()));
            spec.confirm_text = l10n::Get(l10n::StringId::TrayMenuOpenAll);
            spec.cancel_text = l10n::Get(l10n::StringId::Cancel);
            if (!ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor)) break;
        }
        // The same open service as the list: long-path prefixes, the item's
        // folder as working directory, and off the UI thread.
        for (const auto& p : paths) s.ops.OpenWith(p);
        break;
    }
    case kReveal: {
        // Open the first item's folder and select every staged item living there.
        const std::wstring parent = fs::ParentPath(paths.front());
        if (parent.empty()) break;
        std::vector<std::wstring> leaves;
        for (const auto& p : paths) {
            if (_wcsicmp(fs::ParentPath(p).c_str(), parent.c_str()) != 0) continue;
            const size_t slash = p.find_last_of(L"\\/");
            leaves.push_back(slash == std::wstring::npos ? p : p.substr(slash + 1));
        }
        NavigateTo(s, parent);
        if (app::Tab* tab = ActiveTab(s)) {
            tab->pending_selected_names = leaves;
            tab->pending_selection_revision = tab->selection_revision;
            if (!leaves.empty()) tab->pending_selected_name = leaves.front();
            tab->pending_ensure_selection_visible = true;
        }
        break;
    }
    case kClear:
        ClearTrayWithUndo(s);
        break;
    default:
        break;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Shelf ▾ menu: 放置方式 (the tray-wide mode) and 送到 targets that skip
// opening the folder, then 选择文件夹….
void ShowTrayReleaseMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    enum { kCopy = 1, kMove, kPick, kDestBase = 100 };
    std::vector<std::wstring> dests;
    std::wstring current;
    if (const app::Tab* tab = ActiveTab(s); tab && !fs::IsVirtualPath(tab->current_path))
        current = ClipboardPath(fs::NormalizePath(tab->current_path));
    for (const auto& d : TrayDestList(s))
        if (current.empty() || _wcsicmp(d.c_str(), current.c_str()) != 0) dests.push_back(d);
    std::vector<ui::FluentMenuItem> items;
    auto header = [&](l10n::StringId id) {
        ui::FluentMenuItem item;
        item.text = l10n::Get(id);
        item.enabled = false;
        item.secondary = true;
        items.push_back(std::move(item));
    };
    header(l10n::StringId::TrayMenuPlacement);
    {
        ui::FluentMenuItem copy;
        copy.command = kCopy;
        copy.text = l10n::Get(l10n::StringId::TrayReleaseCopy);
        copy.shortcut = l10n::Get(l10n::StringId::TrayDropDefault);
        copy.radio_group = true;
        copy.radio = !s.trayMoveMode;
        items.push_back(std::move(copy));
        ui::FluentMenuItem move;
        move.command = kMove;
        move.text = l10n::Get(l10n::StringId::TrayReleaseMove);
        move.shortcut = L"Shift";
        move.radio_group = true;
        move.radio = s.trayMoveMode;
        move.separator_after = true;
        items.push_back(std::move(move));
    }
    header(l10n::StringId::TrayMenuSendHeader);
    for (size_t i = 0; i < dests.size(); ++i) {
        ui::FluentMenuItem item;
        item.command = kDestBase + static_cast<int>(i);
        std::wstring label = dests[i];
        while (label.size() > 3 && label.back() == L'\\') label.pop_back();
        const size_t slash = label.find_last_of(L"\\/");
        if (slash != std::wstring::npos && slash + 1 < label.size()) label = label.substr(slash + 1);
        item.text = label;
        item.glyph = L"\xE8B7";
        item.tooltip = dests[i];
        item.enabled = fs::IsUncPath(dests[i]) || GetFileAttributesW(dests[i].c_str()) != INVALID_FILE_ATTRIBUTES;
        items.push_back(std::move(item));
    }
    {
        ui::FluentMenuItem pick;
        pick.command = kPick;
        pick.text = l10n::Get(l10n::StringId::TrayPickFolder);
        pick.glyph = L"\xE838";
        items.push_back(std::move(pick));
    }
    s.tooltipText.clear();
    s.hoverSince = 0;
    s.hoverRegion = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    UpdateWindow(s.hwnd);
    s.menu->SetTheme(s.darkMode, s.accentColor);
    const bool move_now = TrayEffectiveMove(s);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(items));
    if (cmd == kCopy || cmd == kMove) {
        s.trayMoveMode = cmd == kMove;
    } else if (cmd == kPick) {
        std::wstring folder;
        if (PickFolder(s, folder, l10n::Get(l10n::StringId::TrayPickFolder).c_str(), L"tray_send") && !folder.empty())
            TraySendTo(s, folder, move_now);
    } else if (cmd >= kDestBase && cmd < kDestBase + static_cast<int>(dests.size())) {
        TraySendTo(s, dests[static_cast<size_t>(cmd - kDestBase)], move_now);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// 送到: release into a folder without opening it; its chip flashes.
void TraySendTo(AppState& s, const std::wstring& dir, bool move) {
    ReleaseTrayTo(s, dir, move);
    s.trayShelf.flash_path = ClipboardPath(fs::NormalizePath(dir));
    s.trayShelf.flash_at = ui::motion::NowMs();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Shelf ZIP: "暂存 N 项.zip" in the current folder, ring on the button.
// Without the built-in compressor the shell's zipped-folder target does it.
void TrayShelfZip(AppState& s) {
    if (s.trayZip.id) return;
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) || tab->net_readonly) return;
    std::vector<std::wstring> paths = TrayLivePaths(s);
    if (paths.empty()) return;
    std::wstring base = l10n::Get(l10n::StringId::TrayZipName);
    if (const size_t at = base.find(L"{n}"); at != std::wstring::npos) base.replace(at, 3, std::to_wstring(paths.size()));
    auto progress = std::make_shared<std::atomic<float>>(0.0f);
    const uint64_t id = CompressPathsTo(s, std::move(paths), tab->current_path, base, progress);
    if (!id) {
        ZipViaShell(TrayLivePaths(s));
        return;
    }
    s.trayZip.id = id;
    s.trayZip.progress = std::move(progress);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

#ifdef PULSE_WITH_SELFTEST
static thread_local CreateTagPickerTestIo* create_tag_test_io = nullptr;
CreateTagPickerTestIo* SetCreateTagPickerTestIo(CreateTagPickerTestIo* io) {
    auto* previous = create_tag_test_io; create_tag_test_io = io; return previous;
}
#endif
void ShowCreateTagPicker(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    constexpr int kCreateTag = app::kCreateTagCommand;
    constexpr int kColorStrip = app::kTagColorStripCommand;
    constexpr int kColorBase = app::kTagColorBaseCommand;
    constexpr int kCustomColor = app::kCustomTagColorCommand;
    uint32_t selected_rgb = TagColorPalette(s)[0];
    auto rebuild = [&](const std::wstring& query) {
        const std::vector<uint32_t>& palette = TagColorPalette(s);
        ui::FluentMenuItem colors;
        colors.command = kColorStrip;
        colors.separator_after = true;
        colors.quick_swatches.reserve(palette.size());
        for (size_t i = 0; i < std::min(palette.size(), app::kMaxTagColorCommands); ++i) {
            ui::FluentMenuSwatch swatch;
            swatch.command = kColorBase + static_cast<int>(i);
            swatch.color = ui::HexColor(palette[static_cast<size_t>(i)]);
            swatch.checked = selected_rgb == palette[static_cast<size_t>(i)];
            colors.quick_swatches.push_back(std::move(swatch));
        }
        std::vector<ui::FluentMenuItem> items;
        items.push_back(std::move(colors));
        ui::FluentMenuItem create;
        create.command = kCreateTag;
        create.text = query.empty() ? l10n::Get(l10n::StringId::TagNameHint)
                                    : TagLabel(l10n::StringId::TagCreateFormat, query);
        create.glyph = L"\xE710";
        create.enabled = !query.empty();
        items.push_back(std::move(create));
        ui::FluentMenuItem custom;
        custom.command = kCustomColor;
        custom.text = l10n::Get(l10n::StringId::CustomColor);
        custom.has_swatch = true;
        custom.swatch_color = ui::HexColor(selected_rgb);
        custom.separator_after = true;
        items.push_back(std::move(custom));
        return items;
    };
    std::wstring name;
    for (;;) {
        s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TagNewHint));
        s.menu->SetFilterMinWidth(300.0f);
        s.menu->SetInitialFilterText(name);
        int command;
        bool committed;
#ifdef PULSE_WITH_SELFTEST
        if (create_tag_test_io) {
            const auto choice = create_tag_test_io->menu(rebuild(name), rebuild);
            command = choice.command; name = choice.name; committed = choice.committed;
        } else
#endif
        {
            command = s.menu->TrackPopup(screen_pt, rebuild(name), rebuild);
            name = s.menu->LastFilterQuery(); committed = s.menu->LastFilterCommitted();
        }
        if (app::IsTagColorCommand(command, TagColorPalette(s).size())) {
            selected_rgb = TagColorPalette(s)[static_cast<size_t>(command - kColorBase)];
            continue;
        }
        if (command == kCustomColor) {
            uint32_t picked = selected_rgb;
            bool accepted;
#ifdef PULSE_WITH_SELFTEST
            if (create_tag_test_io) accepted = create_tag_test_io->color(picked);
            else
#endif
                accepted = ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(), s.scale,
                                           screen_pt, picked, s.darkMode, picked);
            if (accepted) {
                selected_rgb = picked;
                // Accepted custom colors join the swatch strip (last dot).
                AppendCustomTagColor(s, picked);
            }
            continue;
        }
        if ((command == kCreateTag ||
             (command == app::CmdNone && committed)) && !name.empty()) {
            s.places.CreateTag(name, selected_rgb);
        }
        break;
    }
    s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TabMenuSearch));
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// A one-field prompt in the menu (the tag rename pattern): the typed text, or
// empty when the menu was dismissed.
static std::wstring PromptTagText(AppState& s, POINT screen_pt, const std::wstring& placeholder,
                                  l10n::StringId format, l10n::StringId empty_hint) {
    constexpr int kApply = 31300;
    auto rebuild = [format, empty_hint](const std::wstring& query) {
        ui::FluentMenuItem item;
        item.command = kApply;
        item.text = query.empty() ? l10n::Get(empty_hint) : TagLabel(format, query);
        item.glyph = L"\xE8AC";
        item.enabled = !query.empty();
        return std::vector<ui::FluentMenuItem>{ std::move(item) };
    };
    s.menu->SetFilterPlaceholder(placeholder);
    s.menu->SetFilterMinWidth(300.0f);
    const int apply = s.menu->TrackPopup(screen_pt, rebuild(L""), rebuild);
    const std::wstring text = s.menu->LastFilterQuery();
    const bool committed = s.menu->LastFilterCommitted();
    s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TabMenuSearch));
    if (apply == kApply || (apply == app::CmdNone && committed)) return text;
    return {};
}

std::wstring PromptSmartViewName(AppState& s, POINT screen_pt, const std::wstring& suggested) {
    if (!EnsureMenu(s)) return {};
    return PromptTagText(s, screen_pt, suggested, l10n::StringId::TagSmartViewSaveFormat,
                         l10n::StringId::TagSmartViewNameHint);
}

std::wstring CreateTagGroupInteractive(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return {};
    const std::wstring name = PromptTagText(s, screen_pt, l10n::Get(l10n::StringId::TagGroupNameHint),
                                            l10n::StringId::TagGroupCreateFormat,
                                            l10n::StringId::TagGroupNameHint);
    if (name.empty()) return {};
    const std::wstring id = s.places.CreateTagGroup(name);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return id;
}

void ToggleTagGroupRow(AppState& s, const std::wstring& path) {
    const app::TagGroup* group = s.places.FindTagGroup(app::TagGroupIdFromPath(path));
    if (!group) return;
    s.places.SetTagGroupCollapsed(group->id, !group->collapsed);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ShowTagGroupMenu(AppState& s, const std::wstring& group_id, POINT screen_pt) {
    const app::TagGroup* group = s.places.FindTagGroup(group_id);
    if (!group || !EnsureMenu(s)) return;
    constexpr int kRenameGroup = 31500;
    constexpr int kDeleteGroup = 31501;
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem rename;
    rename.command = kRenameGroup;
    rename.text = l10n::Get(l10n::StringId::TagGroupRename);
    rename.glyph = L"\xE8AC";
    items.push_back(std::move(rename));
    ui::FluentMenuItem remove;
    remove.command = kDeleteGroup;
    remove.text = l10n::Get(l10n::StringId::TagGroupDelete);
    remove.glyph = L"\xE74D";
    items.push_back(std::move(remove));
    const std::wstring name = group->name;
    const int command = s.menu->TrackPopup(screen_pt, std::move(items));
    if (command == kRenameGroup) {
        const std::wstring renamed = PromptTagText(s, screen_pt, name, l10n::StringId::TagRenameFormat,
                                                   l10n::StringId::TagRenameHint);
        if (!renamed.empty()) s.places.RenameTagGroup(group_id, renamed);
    } else if (command == kDeleteGroup) {
        // Only the grouping goes; the tags stay, ungrouped.
        s.places.DeleteTagGroup(group_id);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool RenameTagInteractive(AppState& s, const app::TagId& tag_id, POINT screen_pt) {
    const app::ColorTag* tag = s.places.FindTag(tag_id);
    if (!tag || !EnsureMenu(s)) return false;
    // Enter without highlighting the row also confirms the typed name.
    const std::wstring name = PromptTagText(s, screen_pt, tag->name, l10n::StringId::TagRenameFormat,
                                            l10n::StringId::TagRenameHint);
    if (name.empty()) return false;
    const std::vector<std::wstring> affected = s.places.PathsForTag(tag_id);
    if (!s.places.RenameTag(tag_id, name)) return false;
    QueueTagAds(s, BuildTagAdsUpdates(s.places, affected));
    return true;
}

void ShowTagSidebarMenu(AppState& s, const app::TagId& tag_id, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    const app::ColorTag* tag = s.places.FindTag(tag_id);
    if (!tag) return;
    constexpr int kRename = 31000;
    constexpr int kFavorite = 31010;
    constexpr int kNoGroup = 31020;
    constexpr int kNewGroup = 31021;
    constexpr int kGroupBase = 31400;
    constexpr int kCustomColor = 31090;
    constexpr int kColorBase = 31100;
    constexpr int kDelete = 31200;
    constexpr int kMissingClean = 31300;
    constexpr int kMissingRelocate = 31301;
    constexpr int kRuleNew = 31600;
    constexpr int kRuleBase = 31610;   // + n: the tag's n-th rule (click removes it)
    const std::vector<uint32_t>& palette = TagColorPalette(s);
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem rename;
    rename.command = kRename;
    rename.text = l10n::Get(l10n::StringId::TagRename);
    rename.glyph = L"\xE8AC";
    items.push_back(std::move(rename));
    // Favorites own the Alt+1..9 keys; a full set of nine leaves "add" off.
    ui::FluentMenuItem favorite;
    favorite.command = kFavorite;
    favorite.glyph = tag->favorite > 0 ? L"\xE735" : L"\xE734";
    if (tag->favorite > 0) {
        favorite.text = l10n::Get(l10n::StringId::TagFavoriteRemove);
        favorite.shortcut = app::ShownShortcut(L"Alt+" + std::to_wstring(tag->favorite));
    } else {
        favorite.text = l10n::Get(l10n::StringId::TagFavoriteAdd);
        int used = 0;
        for (const auto& other : s.places.tags) used += other.favorite > 0 ? 1 : 0;
        favorite.enabled = used < app::kMaxFavoriteTags;
    }
    items.push_back(std::move(favorite));
    // 移到分组 ▸: the groups (current one checked), 不分组, 新建分组…
    ui::FluentMenuItem move;
    move.text = l10n::Get(l10n::StringId::TagMoveToGroup);
    move.glyph = L"\xE8B7";
    const std::wstring current_group = s.places.TagGroupOf(*tag);
    for (int i = 0; i < static_cast<int>(s.places.tag_groups.size()) && i < 64; ++i) {
        const auto& group = s.places.tag_groups[static_cast<size_t>(i)];
        ui::FluentMenuItem item;
        item.command = kGroupBase + i;
        item.text = group.name;
        item.radio_group = true;
        item.radio = group.id == current_group;
        move.children.push_back(std::move(item));
    }
    ui::FluentMenuItem no_group;
    no_group.command = kNoGroup;
    no_group.text = l10n::Get(l10n::StringId::TagNoGroup);
    no_group.radio_group = true;
    no_group.radio = current_group.empty();
    no_group.separator_after = true;
    move.children.push_back(std::move(no_group));
    ui::FluentMenuItem new_group;
    new_group.command = kNewGroup;
    new_group.text = l10n::Get(l10n::StringId::TagNewGroup);
    new_group.glyph = L"\xE710";
    move.children.push_back(std::move(new_group));
    move.separator_after = true;
    items.push_back(std::move(move));
    bool preset_color = false;
    for (int i = 0; i < static_cast<int>(palette.size()); ++i) {
        const uint32_t rgb = palette[static_cast<size_t>(i)];
        ui::FluentMenuItem color;
        color.command = kColorBase + i;
        if (i < 7) {
            constexpr l10n::StringId colors[] = {
                l10n::StringId::ColorRed, l10n::StringId::ColorOrange,
                l10n::StringId::ColorYellow, l10n::StringId::ColorGreen,
                l10n::StringId::ColorBlue, l10n::StringId::ColorPurple,
                l10n::StringId::ColorGray
            };
            color.text = l10n::Get(colors[i]);
        } else {
            wchar_t hex[8]{};
            swprintf_s(hex, L"#%06X", rgb);
            color.text = hex;
        }
        color.has_swatch = true;
        color.swatch_color = ui::HexColor(rgb);
        color.checked = tag->rgb == rgb;
        preset_color = preset_color || color.checked;
        items.push_back(std::move(color));
    }
    // Any color through the picker; accepted colors join the swatch list.
    ui::FluentMenuItem custom;
    custom.command = kCustomColor;
    custom.text = l10n::Get(l10n::StringId::CustomColor);
    custom.has_swatch = !preset_color;
    custom.swatch_color = ui::HexColor(tag->rgb);
    custom.glyph = preset_color ? L"\xE790" : L"";
    custom.separator_after = true;
    items.push_back(std::move(custom));
    AppendTagRulesMenu(*tag, items, kRuleNew, kRuleBase);
    items.back().separator_after = true;
    AppendMissingTagMenu(*tag, items, kMissingClean, kMissingRelocate);
    ui::FluentMenuItem remove;
    remove.command = kDelete;
    remove.text = l10n::Get(l10n::StringId::TagDelete);
    remove.glyph = L"\xE74D";
    items.push_back(std::move(remove));
    const int command = s.menu->TrackPopup(screen_pt, std::move(items));
    if (command == kRename) {
        RenameTagInteractive(s, tag_id, screen_pt);
    } else if (command == kFavorite) {
        s.places.SetTagFavorite(tag_id, tag->favorite == 0);
    } else if (command == kNoGroup) {
        s.places.SetTagGroup(tag_id, {});
    } else if (command == kNewGroup) {
        const std::wstring group = CreateTagGroupInteractive(s, screen_pt);
        if (!group.empty()) s.places.SetTagGroup(tag_id, group);
    } else if (HandleTagRulesCommand(s, tag_id, command, kRuleNew, kRuleBase, screen_pt)) {
    } else if (command == kMissingClean) {
        CleanMissingTagged(s, {tag_id});
    } else if (command == kMissingRelocate) {
        RelocateMissingTagged(s, tag_id);
    } else if (command >= kGroupBase &&
               command < kGroupBase + static_cast<int>(s.places.tag_groups.size())) {
        s.places.SetTagGroup(tag_id, s.places.tag_groups[static_cast<size_t>(command - kGroupBase)].id);
    } else if (command == kCustomColor) {
        uint32_t picked = tag->rgb;
        if (ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(), s.scale,
                                       screen_pt, picked, s.darkMode, picked)) {
            AppendCustomTagColor(s, picked);
            const std::vector<std::wstring> affected = s.places.PathsForTag(tag_id);
            if (s.places.SetTagColor(tag_id, picked))
                QueueTagAds(s, BuildTagAdsUpdates(s.places, affected));
        }
    } else if (command >= kColorBase && command < kColorBase + static_cast<int>(palette.size())) {
        const std::vector<std::wstring> affected = s.places.PathsForTag(tag_id);
        if (s.places.SetTagColor(tag_id, palette[static_cast<size_t>(command - kColorBase)]))
            QueueTagAds(s, BuildTagAdsUpdates(s.places, affected));
    } else if (command == kDelete) {
        const size_t count = s.places.PathsForTag(tag_id).size();
        ui::ConfirmDialogSpec confirm;
        confirm.title = l10n::Get(l10n::StringId::TagDelete);
        confirm.confirm_text = l10n::Get(l10n::StringId::Delete);
        confirm.cancel_text = l10n::Get(l10n::StringId::Cancel);
        confirm.danger = true;
        confirm.message = count == 0
            ? TagLabel(l10n::StringId::TagDeleteConfirmFormat, tag->name)
            : TagLabel(l10n::StringId::TagDeleteUsedFormat, tag->name, count);
        if (ui::ShowConfirmDialog(s.hwnd, confirm, s.darkMode, s.accentColor)) {
            DeleteTagAndRefreshViews(s, tag_id);
        }
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool DeleteTagAndRefreshViews(AppState& s, const app::TagId& tag_id) {
    if (!s.places.FindTag(tag_id)) return false;
    const auto path = app::MakeTagPath(tag_id);
    std::vector<app::Tab*> affected;
    ForEachPane(s, [&](app::Pane& pane) {
        auto* tab = pane.ActiveTab();
        if (!tab) return;
        std::wstring kind, reference;
        app::ParsePulsePath(tab->current_path, &kind, &reference);
        if (kind == L"tag" && s.places.ResolveTagRef(reference) == tag_id)
            affected.push_back(tab);
        else if (kind == L"tags" && app::ParseTagQuery(reference).Contains(tag_id))
            affected.push_back(tab);
    });
    std::vector<app::TagAdsUpdate> updates;
    s.places.DeleteTag(tag_id, &updates);
    QueueTagAds(s, std::move(updates));
    // Resolve legacy references before deletion changes the catalog indices.
    for (auto* tab : affected) {
        // A combined view drops the deleted term and keeps the others.
        LoadVirtualView(s, *tab, tab->current_path.starts_with(L"pulse:tags:") ? tab->current_path : path);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

// ---------------------------------------------------------------------------
// What the selection is (a drive, a share, a Recycle Bin item, ...) decides
// which commands it gets: toolbar, chip, item menu and shortcuts alike.
app::SelectionCaps SelectionCapsOf(AppState& s) {
    const app::Tab* tab = ActiveTab(s);
    return tab ? app::ComputeSelectionCaps(*tab, &s.places) : app::SelectionCaps{};
}

namespace {
struct SelectedDrive {
    std::wstring root;  // "H:\"
    uint8_t type = 0;
    bool locked = false;
};

std::vector<SelectedDrive> SelectedDrives(const app::Tab& tab) {
    std::vector<SelectedDrive> drives;
    // This PC rows, and the network page's mapped drives (网络驱动器).
    if ((!tab.current_path.empty() && tab.current_path != kNetworkLocationsPath) || !tab.snapshot) return drives;
    for (int index : tab.SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab.EntryCount()) continue;
        const fs::DirEntry e = tab.EntryAt(static_cast<size_t>(index));
        if (!e.drive_type) continue;
        std::wstring root = fs::DriveRootOf(EntryFullPath(tab, index));
        if (!root.empty()) drives.push_back({std::move(root), e.drive_type, e.drive_locked});
    }
    return drives;
}

std::wstring DriveDisplay(const std::wstring& root) {
    return root.size() >= 2 ? root.substr(0, 2) : root;
}

// The selected Pulse network pins (Network view).
std::vector<std::wstring> SelectedNetworkPins(AppState& s) {
    std::vector<std::wstring> pins;
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->current_path != kNetworkLocationsPath) return pins;
    for (const std::wstring& path : SelectedFullPaths(*tab))
        if (s.places.FindNetwork(path) >= 0) pins.push_back(path);
    return pins;
}

// The share a 映射网络驱动器 row maps: one selected \\server\share.
std::wstring SelectedShare(AppState& s) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->SelectedCount() != 1) return {};
    const std::wstring path = SelectedFullPath(s);
    // WNetConnectionDialog1 requires a conventional \\server\\share path,
    // not Win32's internal \\?\\UNC\\ extended prefix.
    return app::IsUncShareRoot(path) ? ClipboardPath(path) : std::wstring{};
}

// 在终端打开 in This PC / a server / a Pulse view opens the selected folder;
// in a real folder it opens that folder, as before.
std::wstring TerminalTarget(AppState& s) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return {};
    const bool real_folder = !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path) &&
        !app::IsUncServerRoot(tab->current_path);
    if (real_folder) return tab->current_path;
    if (tab->SelectedCount() != 1 || !tab->snapshot || tab->selected_index < 0 ||
        static_cast<size_t>(tab->selected_index) >= tab->EntryCount())
        return {};
    const fs::DirEntry e = tab->EntryAt(static_cast<size_t>(tab->selected_index));
    if (!e.is_dir || e.drive_locked) return {};
    std::wstring path = EntryFullPath(*tab, tab->selected_index);
    return fs::IsVirtualPath(path) ? std::wstring{} : path;
}

void RefreshAfterDriveChange(AppState& s) {
    RefreshPath(s, L"", RefreshReason::Explicit);  // This PC
    RequestSidebarRefresh(s, true);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void RunMapNetworkDrive(AppState& s, const std::wstring& share) {
    const DWORD error = app::MapNetworkDrive(s.hwnd, share);
    if (error == NO_ERROR) {
        RefreshAfterDriveChange(s);
        return;
    }
    ShowMapDriveError(s, error);  // app_network_page.cpp; nothing for a cancel
}

void RunDriveVerb(AppState& s, int cmd) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const std::vector<SelectedDrive> drives = SelectedDrives(*tab);
    // A verb on a multi-selection could eject/disconnect several volumes or
    // open several unlock prompts. Explorer's drive verbs are per-drive.
    if (drives.size() != 1) return;
    const SelectedDrive& drive = drives.front();
    if (cmd == app::CmdUnlockDrive && drive.locked) {
        app::StartBitLockerUnlock(s.hwnd, ServiceWindow(s), WM_BITLOCKER_UNLOCK, drive.root);
    } else if (cmd == app::CmdEjectDrive && app::DriveEjectable(drive.root, drive.type)) {
        StartPreparedDriveEject(s, drive.root, drive.type);
    } else if (cmd == app::CmdDisconnectDrive && drive.type == DRIVE_REMOTE) {
        app::StartDriveDisconnect(s.hwnd, WM_DRIVE_VERB, drive.root, false);
    }
}
} // namespace

bool UnpinSelectedNetworks(AppState& s) {
    bool changed = false;
    for (const std::wstring& pin : SelectedNetworkPins(s)) changed = s.places.UnpinNetwork(pin) || changed;
    if (!changed) return false;
    // The Network view lists the pins too (ShowNetworkPlaceMenu does the same).
    ForEachPane(s, [&](app::Pane& pane) {
        if (auto* tab = pane.ActiveTab(); tab && tab->current_path == kNetworkLocationsPath)
            FillNetworkLocationsView(s, *tab);
    });
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

void RenameSelected(AppState& s) {
    // A share, a network location, a Recycle Bin item or a locked drive has no
    // name to change here (drives rename their label).
    const app::SelectionCaps caps = SelectionCapsOf(s);
    if (!caps.rename) return;
    // Several files: the same command (F2, the item menu, the strip) opens the
    // batch rename dialog instead of editing one name in place.
    const app::Tab* tab = ActiveTab(s);
    if (caps.kind == app::SelectionKind::Files && tab && tab->SelectedCount() >= 2) {
        ShowBatchRename(s);
        return;
    }
    ShowRenameOverlay(s);
}

void ApplyDriveVerbResult(AppState& s, const app::DriveVerbResult& result) {
    const bool eject = result.verb == app::DriveVerb::Eject;
    if (eject) CompletePreparedDriveEject(s, result.root, result.error == NO_ERROR);
    const std::wstring drive = DriveDisplay(result.root);
    if (result.error == NO_ERROR) {
        if (!eject) RefreshAfterDriveChange(s);
        return;
    }
    ui::ConfirmDialogSpec spec;
    spec.tone = ui::ConfirmTone::Warning;
    if (result.verb == app::DriveVerb::Disconnect && result.open_files) {
        spec.title = l10n::Get(l10n::StringId::Disconnect).c_str() + drive + l10n::Get(l10n::StringId::Text2738).c_str();
        spec.message = l10n::Get(l10n::StringId::FilesOrProgramsOnThisDriveAreOpenDisconnectingAnywayMayLoseU).c_str();
        spec.confirm_text = l10n::Get(l10n::StringId::DisconnectAnyway).c_str();
        spec.danger = true;
        spec.default_choice = ui::ConfirmChoice::Cancel;
        if (ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor))
            app::StartDriveDisconnect(s.hwnd, WM_DRIVE_VERB, result.root, true);
        return;
    }
    spec.title = (eject ? l10n::Get(l10n::StringId::CannotEject).c_str() :
        l10n::Get(l10n::StringId::CannotDisconnectNetworkDrive).c_str()) + drive;
    if (eject && (result.error == ERROR_DEVICE_IN_USE || result.block != app::EjectBlock::None)) {
        app::DescribeEjectBlock(spec, result);
    } else {
        wchar_t* text = nullptr;
        FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, result.error, 0, reinterpret_cast<wchar_t*>(&text), 0, nullptr);
        spec.message = text ? text : L"";
        if (text) LocalFree(text);
        wchar_t code[64]{};
        swprintf_s(code, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), result.error);
        spec.note = code;
    }
    spec.confirm_text = l10n::Get(l10n::StringId::IntegrationRetry).c_str();
    spec.cancel_text = l10n::Get(l10n::StringId::Close).c_str();
    for (;;) {
        const auto choice = ui::ShowConfirmDialogEx(s.hwnd, spec, s.darkMode, s.accentColor);
        if (choice == ui::ConfirmChoice::Cancel) return;
        if (!eject) {
            app::StartDriveDisconnect(s.hwnd, WM_DRIVE_VERB, result.root, false);
            return;
        }
        const ops::LockOwner* selected = nullptr;
        if (choice == ui::ConfirmChoice::Secondary) {
            if (result.owners.empty()) return;
            if (result.owners.size() == 1) selected = &result.owners.front();
            else {
                if (!EnsureMenu(s)) return;
                std::vector<ui::FluentMenuItem> items;
                for (const auto& owner : result.owners) {
                    auto& item = items.emplace_back();
                    item.text = app::EjectOwnerLabel(owner);
                    item.command = static_cast<int>(items.size());
                    item.enabled = owner.closable;
                }
                POINT point{};
                GetCursorPos(&point);
                const int command = s.menu->TrackPopup(point, std::move(items));
                if (command <= 0 || static_cast<size_t>(command) > result.owners.size()) continue;
                selected = &result.owners[command - 1];
            }
            if (!selected->closable || !ui::ShowConfirmDialog(s.hwnd, app::ConfirmEndEjectOwner(*selected),
                                                              s.darkMode, s.accentColor)) continue;
        }
        const auto type = static_cast<uint8_t>(GetDriveTypeW(result.root.c_str()));
        StartPreparedDriveEject(s, result.root, type, &result, selected);
        return;
    }
}

// 始终保留在此设备上 / 释放空间: flip the pin attributes of the selection (and
// everything under selected folders) off the UI thread, then report back with
// WM_CLOUD_PIN_DONE. The sync engine does the downloading or freeing; the
// watcher's attribute notifications redraw the rows as their state moves.
static void RunCloudPin(AppState& s, fs::CloudPinAction action) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::vector<std::wstring> paths = SelectedFullPaths(*tab);
    if (paths.size() != tab->SelectedCount() || !app::AreCloudFilesPaths(paths)) return;
    const HWND hwnd = s.hwnd;
    // Its own thread: a large pinned tree must not hold up folder loads queued
    // on the worker pool.
    std::thread([hwnd, action, paths = std::move(paths)] {
        const fs::CloudPinResult result = fs::ApplyCloudPin(paths, action);
        if (hwnd && IsWindow(hwnd))
            PostMessageW(hwnd, WM_CLOUD_PIN_DONE, static_cast<WPARAM>(action),
                         static_cast<LPARAM>(std::min<size_t>(result.failed, 0x7FFFFFFF)));
    }).detach();
}

static void FlipToolbarTool(AppState& s, size_t index);

// AI 整理此文件夹… (task 46 ⑦): opens the assistant with a sentence about the
// folder (or the selection) and selects its editable end; never sends.
static void AiOrganizeHere(AppState& s) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) ||
        !AiAssistantEnabled(s) || !AiAgentConnected()) return;
    const size_t picked = tab->SelectedCount();
    std::wstring head = l10n::Get(picked > 0 ? l10n::StringId::AiOrgHereSel : l10n::StringId::AiOrgHere);
    const std::wstring key = picked > 0 ? L"{n}" : L"{folder}";
    if (const size_t at = head.find(key); at != std::wstring::npos)
        head.replace(at, key.size(), picked > 0 ? std::to_wstring(picked) : app::TabTitle(tab->current_path));
    const size_t from = head.size();
    AiAssistantOpen(s);
    AiAssistantFillComposer(s, head + l10n::Get(l10n::StringId::AiOrgHereTail), from);
}

namespace {
constexpr int kNativePinCommandOffset = 0x10000000;
bool HandleNativeCommandPin(AppState& state, int command) {
    if (command < 0x30000000 || command >= 0x40000000) return false;
    extensions::native::ToggleCommandPin(state, command - kNativePinCommandOffset);
    return true;
}
void AddNativePinAction(AppState& state, ui::FluentMenuItem& row) {
    if (row.command < 0x20000000 || row.command >= 0x30000000) return;
    const bool pinned = extensions::native::IsCommandPinned(state, row.command);
    row.trailing_command = row.command + kNativePinCommandOffset;
    row.trailing_glyph = ui::command_icons::kGlyphPinToolbar;
    row.trailing_glyph_always = true;
    row.trailing_lit = pinned;
    row.tooltip += L" · " + std::wstring(l10n::Get(pinned ? l10n::StringId::ToolbarRemoveTool : l10n::StringId::PinToToolbar));
}
}
bool AppendNativeCommandRows(AppState& state, std::vector<ui::FluentMenuItem>& items) {
    bool waiting_for_seven_zip = false;
    auto rows = extensions::native::ContextMenuCommandRows(state, &waiting_for_seven_zip);
    if (rows.empty()) return waiting_for_seven_zip;
    app::InsertNativeContextRows(items, std::move(rows));
    return waiting_for_seven_zip;
}

#ifdef PULSE_WITH_TEST_HOOKS
namespace {
std::function<DWORD(const app::native_explorer::Request&)> g_native_explorer_dispatch_test_sink;
}
void SetNativeExplorerDispatchTestSink(std::function<DWORD(const app::native_explorer::Request&)> sink) {
    g_native_explorer_dispatch_test_sink = std::move(sink);
}
#endif

namespace {
std::optional<app::native_explorer::Request> NativeExplorerRequestForTab(const app::Tab* tab, int command) {
    if (!tab || IsRecycleTab(tab) || IsDeviceTab(tab) || IsVfsFolder(tab->current_path)) return std::nullopt;
    if (command == app::CmdOpenNativeExplorerHere)
        return app::NativeExplorerMenuRequest(command, tab->current_path, {});
    if (!tab->snapshot || tab->SelectedCount() != 1 ||
        app::RecycleSelectionOf(*tab) != app::RecycleSelection::None) return std::nullopt;
    const auto selected = tab->SelectedIndices();
    if (selected.size() != 1 || selected.front() < 0 ||
        static_cast<size_t>(selected.front()) >= tab->EntryCount()) return std::nullopt;
    const auto entry = tab->EntryAt(static_cast<size_t>(selected.front()));
    return app::NativeExplorerMenuRequest(command, tab->current_path,
        {{EntryFullPath(*tab, selected.front()), entry.is_dir}});
}
}

// 文件夹外观 ▸ (folder card style): follow Settings, a picture of one's own
// (选择封面图片…, its file name at the right once chosen), one of the seven
// textures, or a colour. Values are FolderLookStore's; command = base + value.
static ui::FluentMenuItem BuildFolderLookMenu(int current, const std::wstring& cover) {
    using I = l10n::StringId;
    ui::FluentMenuItem menu;
    menu.text = l10n::Get(I::FolderLookMenu);
    menu.glyph = L"\xE790";  // color
    const auto row = [&](int value, I name) {
        ui::FluentMenuItem item;
        item.command = app::CmdFolderLookBase + value;
        item.text = l10n::Get(name);
        item.radio_group = true;
        item.radio = current == value;
        return item;
    };
    menu.children.push_back(row(0, I::FolderLookDefault));
    menu.children.back().radio = current == 0 && cover.empty();
    ui::FluentMenuItem picture;
    picture.command = app::CmdFolderCoverPick;
    picture.text = l10n::Get(I::FolderCoverPick);
    picture.radio_group = true;
    picture.radio = !cover.empty();
    if (!cover.empty()) {
        std::wstring name = std::filesystem::path(cover).filename().wstring();
        if (name.size() > 24) name = name.substr(0, 22) + L"\u2026";
        picture.shortcut = std::move(name);
    }
    picture.separator_after = true;
    menu.children.push_back(std::move(picture));
    static constexpr I kNames[] = {I::FolderCardSilver, I::FolderCardChampagne, I::FolderCardViolet, I::FolderCardCrimson,
                                   I::FolderCardJade, I::FolderCardMist, I::FolderCardPlum};
    static constexpr uint32_t kSwatch[] = {0xC3C8D0, 0xD6C3A0, 0x6E4FA8, 0xA21E14, 0x2F5A3C, 0xB8C6E3, 0x4A2F3E};
    for (int i = 0; i < 7; ++i) {
        auto item = row(app::kFolderLookTextureFirst + i, kNames[i]);
        item.has_swatch = true;
        item.swatch_color = ui::HexColor(kSwatch[i]);
        menu.children.push_back(std::move(item));
    }
    menu.children.back().separator_after = true;
    ui::FluentMenuItem colors;
    colors.command = app::CmdFolderLookBase + 19;
    for (int i = 0; i < app::kFolderLookColorCount; ++i) {
        ui::FluentMenuSwatch swatch;
        swatch.command = app::CmdFolderLookBase + app::kFolderLookColorFirst + i;
        swatch.color = ui::HexColor(app::kFolderLookColors[i]);
        swatch.checked = current == app::kFolderLookColorFirst + i;
        colors.quick_swatches.push_back(std::move(swatch));
    }
    menu.children.push_back(std::move(colors));
    return menu;
}

static void SetFolderLookOfSelection(AppState& s, int look) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->SelectedCount() != 1) return;
    const auto picked = tab->SelectedIndices();
    if (picked.empty()) return;
    const std::wstring folder = EntryFullPath(*tab, picked[0]);
    if (!folder.empty() && app::FolderLookStore::Instance().Set(folder, look)) InvalidateRect(s.hwnd, nullptr, FALSE);
}

// 选择封面图片…: Windows' picture dialog, opened in the folder; the picture becomes its card cover.
static void PickFolderCoverOfSelection(AppState& s) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->SelectedCount() != 1) return;
    const auto picked = tab->SelectedIndices();
    if (picked.empty()) return;
    const std::wstring folder = EntryFullPath(*tab, picked[0]);
    if (folder.empty()) return;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                reinterpret_cast<void**>(&dlg))) || !dlg) return;
    const std::wstring images = l10n::Get(l10n::StringId::PickerPictures);
    const COMDLG_FILTERSPEC spec{images.c_str(),
        L"*.jpg;*.jpeg;*.png;*.bmp;*.gif;*.webp;*.tif;*.tiff;*.heic;*.heif;*.avif;*.ico;"
        L"*.mp4;*.mkv;*.avi;*.mov;*.wmv;*.webm;*.m4v;*.mpeg;*.mpg"};
    dlg->SetFileTypes(1, &spec);
    const std::wstring current = app::FolderLookStore::Instance().Cover(folder);
    IShellItem* start = nullptr;
    const std::wstring start_dir = current.empty() ? folder : std::filesystem::path(current).parent_path().wstring();
    if (SUCCEEDED(SHCreateItemFromParsingName(start_dir.c_str(), nullptr, IID_PPV_ARGS(&start))) && start) {
        dlg->SetFolder(start);
        start->Release();
    }
    std::wstring chosen;
    if (SUCCEEDED(dlg->Show(s.hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                chosen = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
    if (!chosen.empty() && FolderCardPictureRank(chosen) < 2 &&
        app::FolderLookStore::Instance().SetCover(folder, chosen))
        InvalidateRect(s.hwnd, nullptr, FALSE);
}

// The folder a selected picture can be the cover of (the folder it is in), or empty.
static std::wstring CoverFolderOfSelection(AppState& s, std::wstring* picture = nullptr) {
    const app::Tab* tab = ActiveTab(s);
    if (!s.appPrefs.folder_card_style || !tab || tab->SelectedCount() != 1 || IsRecycleTab(tab)) return {};
    const auto picked = tab->SelectedIndices();
    if (picked.empty() || picked[0] < 0 || picked[0] >= static_cast<int>(tab->EntryCount())) return {};
    if (tab->EntryAt(static_cast<size_t>(picked[0])).is_dir) return {};
    const std::wstring file = app::FolderLookStore::PlainCoverPath(EntryFullPath(*tab, picked[0]));
    if (file.empty() || fs::IsVirtualPath(file) || FolderCardPictureRank(file) >= 2 ||
        !app::FolderLookStore::ValidCoverPath(file)) return {};
    const std::wstring folder = std::filesystem::path(file).parent_path().wstring();
    if (folder.size() <= 3) return {};  // a drive root has no card
    if (picture) *picture = file;
    return folder;
}

// 设为文件夹封面: the picture becomes the card cover of the folder it is in;
// on the picture that already is, 取消文件夹封面 gives the folder its look back.
static void SetPictureAsParentCover(AppState& s) {
    std::wstring picture;
    const std::wstring folder = CoverFolderOfSelection(s, &picture);
    if (folder.empty()) return;
    auto& store = app::FolderLookStore::Instance();
    const bool clear = store.Cover(folder) == picture;
    if (!store.SetCover(folder, clear ? std::wstring{} : picture)) return;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Suggest,
                                   l10n::Get(clear ? l10n::StringId::FolderCoverClearDone : l10n::StringId::FolderCoverSetDone),
                                   std::filesystem::path(folder).filename().wstring(), {}, {}, 2500);
}

namespace {
void CutSelectionFromWindow(AppState& s) {
    const auto* tab = ActiveTab(s);
    if (!IsDeviceTab(tab)) {
        CollectToTray(s, true);
        return;
    }
    using I = l10n::StringId;
    const HWND owner = s.hwnd;
    const app::PortableCutIntent intent{GetClipboardSequenceNumber(), tab->current_path, SelectedShellIds(*tab)};
    if (intent.ids.empty()) return;
    ui::ConfirmDialogSpec copy;
    copy.title = l10n::Get(I::Cut);
    copy.message = l10n::Get(I::ThisFileOperationIsNotSupported) + L" " +
        l10n::Get(I::TryInstead) + L" " + l10n::Get(I::Copy);
    copy.confirm_text = l10n::Get(I::Copy);
    copy.default_choice = ui::ConfirmChoice::Cancel;
    if (!ui::ShowConfirmDialog(owner, copy, s.darkMode, s.accentColor) || GetAppState(owner) != &s) return;
    tab = ActiveTab(s);
    if (!IsDeviceTab(tab) || !intent.Matches(GetClipboardSequenceNumber(), tab->current_path, SelectedShellIds(*tab))) return;
    // Publish COPY even to Explorer. Never leave a device cut on the system clipboard.
    CollectToTray(s, false);
}

// UI-only owner token: a recycled HWND must not receive a prior window's result.
constexpr wchar_t kOpaquePasteOwner[] = L"Pulse.Clipboard.CopyOwner";
struct PasteWatch {
    HWND owner{};
    UINT_PTR timer{};
    ULONGLONG launch{};
    std::shared_ptr<app::OpaqueClipboardCopy> job;
    bool warned = false;
};
thread_local PasteWatch paste_watch;

void CALLBACK PollOpaquePaste(HWND, UINT, UINT_PTR id, DWORD) {
    auto& watch = paste_watch;
    if (!watch.job || watch.timer != id) return;
    const bool owner_valid = GetPropW(watch.owner, kOpaquePasteOwner) == watch.job.get();
    const bool finished = watch.job->finished.load(std::memory_order_acquire);
    using I = l10n::StringId;
    if (owner_valid && !finished) {
        // Do not abandon a slow copy or replay it after the notice. Drop
        // may already be writing and a late result still belongs to this owner.
        if (!watch.warned && GetTickCount64() - watch.launch >= 90000) {
            watch.warned = true;
            diagnostics::runtime::Event("shell_clipboard_copy_pending", {});
            if (auto* state = GetAppState(watch.owner))
                state->notification_toast.Show(watch.owner, l10n::Get(I::Paste), l10n::Get(I::SettingsTransferBusy), false);
        }
        return;
    }
    KillTimer(nullptr, id);
    const HWND owner = watch.owner;
    auto job = std::move(watch.job);
    watch = {};
    if (!finished) job->cancel.store(true); // effective only before Drop
    if (!owner_valid) return;
    RemovePropW(owner, kOpaquePasteOwner);
    auto* state = GetAppState(owner);
    if (!state) return;
    const HRESULT hr = job->result;
    diagnostics::runtime::Event("shell_clipboard_copy_only", {{"hresult", static_cast<uint32_t>(hr)}});
    // Even a failed drop may have created files. Refresh only the pinned target.
    RefreshPath(*state, job->destination, RefreshReason::OperationCompleted);
    if (hr == S_OK || hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || GetAppState(owner) != state) return;
    std::wstring message = l10n::Get(I::OperationFailedMessage);
    if (hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED))
        message = l10n::Get(I::ThisFileOperationIsNotSupported) + L" " + l10n::Get(I::TryInstead) + L" " + l10n::Get(I::Copy);
    else if (hr == HRESULT_FROM_WIN32(ERROR_RETRY)) message = l10n::Get(I::CouldNotReadClipboardFilesTryAgain);
    state->notification_toast.Show(owner, l10n::Get(I::Paste), message, false);
}

HRESULT StartOpaquePaste(HWND owner, const std::wstring& destination, DWORD sequence) {
    if (paste_watch.job) return HRESULT_FROM_WIN32(ERROR_BUSY);
    auto job = std::make_shared<app::OpaqueClipboardCopy>(destination, sequence);
    if (!SetPropW(owner, kOpaquePasteOwner, job.get())) return E_FAIL;
    const UINT_PTR timer = SetTimer(nullptr, 0, 125, PollOpaquePaste);
    const HRESULT hr = timer ? app::OpaqueClipboardCopy::Start(job, ops::PasteShellClipboardAtSequence) : E_FAIL;
    if (FAILED(hr)) {
        if (timer) KillTimer(nullptr, timer);
        RemovePropW(owner, kOpaquePasteOwner);
        return hr;
    }
    paste_watch = {owner, timer, GetTickCount64(), std::move(job)};
    return S_OK;
}

void PasteFilesFromWindow(AppState& s) {
    const auto* tab = ActiveTab(s);
    if (!CanCreateHere(tab) || IsClipboardFormatAvailable(CF_HDROP)) {
        // Existing local file-list worker, phone destinations and archive operations.
        PasteIntoCurrent(s);
        return;
    }
    CancelFileClipboardPaste(s);
    if (!ops::ClipboardHasShellFiles()) return;
    using I = l10n::StringId;
    const HWND owner = s.hwnd;
    const app::ShellPasteIntent intent{GetClipboardSequenceNumber(), tab->current_path,
                                       TreeTransferDestinationsForTab(*tab)};
    std::vector<std::wstring> ids;
    bool cut = false;
    const bool identified = ops::ReadClipboardShellItems(ids, cut);
    if (GetAppState(owner) != &s) return;
    tab = ActiveTab(s);
    if (!CanCreateHere(tab)) return;
    switch (intent.Resolve(GetClipboardSequenceNumber(), tab->current_path, TreeTransferDestinationsForTab(*tab), identified)) {
    case app::ShellPasteRoute::Changed:
        s.notification_toast.Show(owner, l10n::Get(I::Paste), l10n::Get(I::CouldNotReadClipboardFilesTryAgain), false);
        return;
    case app::ShellPasteRoute::Identified:
        SubmitTreeTransfer(s, ids, intent.targets, cut);
        return;
    case app::ShellPasteRoute::InvalidTarget:
        s.notification_toast.Show(owner, l10n::Get(I::Paste), l10n::Get(I::TreeTransferShellSingleTarget), false);
        return;
    case app::ShellPasteRoute::CopyOnly:
        break;
    }
    // A virtual source (archive, attachment, unknown Shell item) must never
    // be handed to an unqualified "paste" that reopens a newer clipboard.
    const auto& destination = intent.targets.folders.front();
    const HRESULT hr = StartOpaquePaste(owner, destination, intent.sequence);
    if (SUCCEEDED(hr)) ArmArrivalSelection(s, nullptr, 0, 8000);
    else s.notification_toast.Show(owner, l10n::Get(I::Paste),
        l10n::Get(hr == HRESULT_FROM_WIN32(ERROR_BUSY) ? I::SettingsTransferBusy : I::OperationFailedMessage), false);
}
} // namespace

void DispatchMenuCommand(AppState& s, int cmd) {
    if (cmd >= app::CmdFolderLookBase && cmd < app::CmdFolderLookBase + 19) {
        SetFolderLookOfSelection(s, cmd - app::CmdFolderLookBase);
        return;
    }
    if (cmd == app::CmdFolderCoverPick) { PickFolderCoverOfSelection(s); return; }
    if (cmd == app::CmdFolderCoverFromPicture) { SetPictureAsParentCover(s); return; }
    if (cmd == 35004) { RestoreToolbarDrag(s); return; }
    if (cmd == 35010) { ShowSortDropdown(s); return; }
    if (cmd == 35011) { ShowFilterEditor(s); return; }
    if (cmd == 35012) { ShowGroupDropdown(s); return; }
    if (extensions::native::HandleDynamicMenuCommand(s, cmd)) return;
    if (HandleNativeCommandPin(s, cmd)) return;
    if (extensions::native::HandleContributedCommand(s, cmd)) return;
    if (extensions::native::HandlePackageCommand(s, cmd)) return;
    if (HandleNetworkPageCommand(s, cmd)) return;  // 连接服务器, 最近访问, ...
    if (const app::Tab* git_tab = ActiveTab(s); git_tab && HandleGitCommand(s, cmd, git_tab->git_root)) return;  // toolbar Git pins
    if (cmd >= app::CmdToolbarToolBase && cmd < app::CmdToolbarToolEnd &&
        cmd < app::CmdToolbarToolBase + static_cast<int>(app::kToolbarToolCount)) {
        const size_t tool = static_cast<size_t>(cmd - app::CmdToolbarToolBase);
        if (app::kToolbarToolIds[tool] == L"split") ShowSplitDropdown(s);
        else FlipToolbarTool(s, tool);
        return;
    }
    if (cmd == app::CmdManageAliases) {
        ShowAliasManager(s);
        return;
    }
    if (cmd >= app::CmdAliasDisplayBase && cmd < app::CmdAliasDisplayBase + 3) {
        app::AliasStore::Instance().SetDisplay(static_cast<app::AliasDisplay>(cmd - app::CmdAliasDisplayBase));
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    if (cmd >= app::CmdNewPrimaryBase && cmd < app::CmdNewPrimaryBase + 3) {
        s.appPrefs.toolbar_new_primary = cmd - app::CmdNewPrimaryBase;
        if (!s.isolatedTest) s.appPrefs.Save();
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    const bool needs_files=cmd==app::CmdProperties || cmd==app::CmdOpenPath || cmd==app::CmdOpenInNewTab || cmd==app::CmdOpenNativeExplorer || cmd==app::CmdRename ||
        cmd==app::CmdGroupIntoFolder || cmd==app::CmdDissolveFolder || cmd==app::CmdSetAlias ||
        cmd==app::CmdCloudKeep || cmd==app::CmdCloudFree;
    if(needs_files && DeferContentSelection(s,[cmd](AppState& v){DispatchMenuCommand(v,cmd);})) return;
    if (cmd >= app::CmdViewBase && cmd < app::CmdViewBase + 8) {
        ChooseViewMode(s, ui::ViewModeFromIndex(cmd - app::CmdViewBase));
        return;
    }
    if (cmd == app::CmdViewAutoWall) {
        TogglePhotoWallDefault(s);
        return;
    }
    if (cmd == app::CmdViewWall) {
        ShowIconWall(s, true);
        return;
    }
    switch (cmd) {
    case app::CmdCompressZip:
        CompressSelection(s);
        break;
    case app::CmdToggleFolderSizes:
        s.appPrefs.folder_size_auto = !s.appPrefs.folder_size_auto;
        if (!s.isolatedTest) s.appPrefs.Save();
        InvalidateRect(s.hwnd, nullptr, FALSE);
        break;
    case app::CmdApplyViewToAllFolders:
        ApplyViewToAllFolders(s);
        break;
    case app::CmdApplyGroupToAllFolders:
        if (const app::Tab* tab = ActiveTab(s)) ApplyGroupToAllFolders(s, tab->group_by);
        break;
    case app::CmdRefresh:
        RequestSidebarRefresh(s);
        s.renderer.RefreshFolderThumbnails();
        if (const auto* tab = ActiveTab(s)) {
            s.store.MarkDirty(tab->current_path);
            RefreshFolderFromUser(s);
        }
        break;
    case app::CmdFolderProperties:
        if (const auto* tab = ActiveTab(s); IsDeviceTab(tab)) {
            const std::wstring id = app::DeviceRegistry::Instance().FolderShellId(tab->current_path);
            if (!id.empty()) RunDeviceVerb(s, {id}, L"properties");
        } else if (tab && !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path)) {
            s.ops.ShowProperties(ClipboardPath(tab->current_path));
        }
        break;
    case app::CmdSortName:
    case app::CmdSortModified:
    case app::CmdSortType:
    case app::CmdSortSize:
    case app::CmdSortPath:
        if (const auto* tab = ActiveTab(s)) {
            constexpr ui::SortColumn columns[] = { ui::SortColumn::Name, ui::SortColumn::Mtime,
                ui::SortColumn::Type, ui::SortColumn::Size, ui::SortColumn::Path };
            SetSort(s, columns[cmd - app::CmdSortName], tab->sort_direction);
        }
        break;
    case app::CmdSortCreated:
    case app::CmdSortAccessed:
        if (const auto* tab = ActiveTab(s))
            SetSort(s, cmd == app::CmdSortCreated ? ui::SortColumn::Created : ui::SortColumn::Accessed,
                    tab->sort_direction);
        break;
    case app::CmdSortAscending:
    case app::CmdSortDescending:
        if (const auto* tab = ActiveTab(s))
            SetSort(s, tab->sort_column, cmd == app::CmdSortAscending
                ? ui::SortDirection::Asc : ui::SortDirection::Desc);
        break;
    case app::CmdGroupNone:
    case app::CmdGroupName:
    case app::CmdGroupDate:
    case app::CmdGroupType:
    case app::CmdGroupSize:
    case app::CmdGroupTag:
    case app::CmdGroupLocation:
        SetGroupBy(s, cmd - app::CmdGroupNone);
        break;
    case app::CmdFolderSortTop:
    case app::CmdFolderSortFollow:
    case app::CmdFolderSortMixed:
        SetFolderSort(s, cmd - app::CmdFolderSortTop);
        break;
    case app::CmdOpen: OpenSelected(s); break;
    case app::CmdViewRecentChanges:
        if (const auto* tab = ActiveTab(s)) {
            const auto path = app::RecentChangesMenuPath(*tab, false);
            if (!path.empty()) OpenChangeView(s, path);
        }
        break;
    case app::CmdCompareSideBySide: OpenFoldersSideBySide(s); break;
    case app::CmdCompareToggle: {
        const app::LayoutTab* lt = s.window_tabs.Active();
        SetFolderCompare(s, !(lt && lt->compare));
        break;
    }
    case app::CmdCompareDiffOnly: ToggleCompareDiffOnly(s); break;
    case app::CmdOpenNativeExplorer:
    case app::CmdOpenNativeExplorerHere: {
        const auto request = NativeExplorerRequestForTab(ActiveTab(s), cmd);
        DWORD error = ERROR_INVALID_PARAMETER;
        if (request) {
#ifdef PULSE_WITH_TEST_HOOKS
            if (s.isolatedTest && g_native_explorer_dispatch_test_sink)
                error = g_native_explorer_dispatch_test_sink(*request);
            else
#endif
                error = app::native_explorer::OpenAsync(*request, s.hwnd);
        }
        if (error != ERROR_SUCCESS)
            s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Suggest,
                l10n::Get(l10n::StringId::OpenNativeExplorerFailed), {}, {}, {}, 4500);
        break;
    }
    case app::CmdOpenInOtherPane: {
        app::Tab* tab = ActiveTab(s);
        if (!tab || !tab->snapshot || tab->SelectedCount() != 1) break;
        const auto selected = tab->SelectedIndices();
        if (selected.empty() || selected[0] < 0 || selected[0] >= static_cast<int>(tab->EntryCount()) ||
            !tab->EntryAt(static_cast<size_t>(selected[0])).is_dir) break;
        OpenInOtherPane(s, EntryFullPath(*tab, selected[0]));
        break;
    }
    case app::CmdOpenInOtherPaneHere:
        if (const app::Tab* tab = ActiveTab(s)) OpenInOtherPane(s, tab->current_path);
        break;
    case app::CmdCopyToPicked:
    case app::CmdMoveToPicked: {
        std::wstring picked;
        if (PickFolder(s, picked, l10n::Get(l10n::StringId::QuickAccessChooseFolder).c_str(), L"transfer") &&
            !picked.empty())
            TransferSelectionToFolder(s, picked, cmd == app::CmdMoveToPicked);
        break;
    }
    case app::CmdOpenInNewTab: {
        app::Tab* tab = ActiveTab(s);
        if (!tab || !tab->snapshot) break;
        for (int index : tab->SelectedIndices()) {
            if (index < 0 || index >= static_cast<int>(tab->EntryCount())) continue;
            const fs::DirEntry& entry = tab->EntryAt(static_cast<size_t>(index));
            if (!entry.is_dir) continue;
            const std::wstring path = EntryFullPath(*tab, index);
            if (!path.empty()) OpenFolderTab(s, path);
        }
        break;
    }
    case app::CmdOpenPath: {
        // Reveal the hit in its containing folder (search results).
        app::Tab* tab = ActiveTab(s);
        const std::wstring full = tab ? SelectedFullPath(s) : L"";
        if (!full.empty()) {
            const std::wstring parent = fs::ParentPath(full);
            const size_t slash = full.find_last_of(L"\\/");
            const std::wstring leaf =
                slash == std::wstring::npos ? full : full.substr(slash + 1);
            if (!parent.empty() && !leaf.empty()) {
                NavigateTo(s, parent);
                tab->pending_selected_name = leaf;
                tab->pending_selected_names = { leaf };
                tab->pending_selection_revision = tab->selection_revision;
                tab->pending_ensure_selection_visible = true;
                if (tab->snapshot) {
                    for (size_t i = 0; i < tab->snapshot->size(); ++i) {
                        if (_wcsicmp((*tab->snapshot)[i].name.c_str(), leaf.c_str()) != 0) continue;
                        tab->SelectOnly(static_cast<int>(i));
                        tab->pending_selection_revision = tab->selection_revision;
                        EnsureRowVisible(s, *tab, static_cast<int>(i));
                        break;
                    }
                }
            }
        }
        break;
    }
    case app::CmdCut:
    case app::CmdCopy:
    case app::CmdPaste:
        if (s.renameIndex >= 0 && s.hwndRenameEdit && IsWindowVisible(s.hwndRenameEdit)) {
            SendMessageW(s.hwndRenameEdit,
                         cmd == app::CmdCut ? WM_CUT : cmd == app::CmdCopy ? WM_COPY : WM_PASTE, 0, 0);
            if (IsWindow(s.hwndRenameEdit) && GetFocus() != s.hwndRenameEdit) SetFocus(s.hwndRenameEdit);
            InvalidateRect(s.hwnd, nullptr, FALSE);
            break;
        }
        if (cmd == app::CmdCut) CutSelectionFromWindow(s);
        else if (cmd == app::CmdCopy) CollectToTray(s, false);
        else PasteFilesFromWindow(s);
        break;
    case app::CmdDelete: DeleteSelected(s, (GetKeyState(VK_SHIFT) & 0x8000) != 0); break;
    case app::CmdRename: RenameSelected(s); break;
    case app::CmdEjectDrive:
    case app::CmdDisconnectDrive:
    case app::CmdUnlockDrive: RunDriveVerb(s, cmd); break;
    case app::CmdMapNetworkDrive: RunMapNetworkDrive(s, SelectedShare(s)); break;
    case app::CmdUnpinNetwork: UnpinSelectedNetworks(s); break;
    case app::CmdBatchRename: ShowBatchRename(s); break;
    case app::CmdGroupIntoFolder: GroupSelectionIntoFolder(s); break;
    case app::CmdFindDuplicates: app::dup::FindInFolder(s); break;
    case app::CmdAiOrganizeHere: AiOrganizeHere(s); break;
    case app::CmdDupKeepThis: app::dup::KeepSelected(s); break;
    case app::CmdDupReapplyRules: app::dup::ReapplyRules(s); break;
    case app::CmdDissolveFolder: DissolveSelectedFolders(s); break;
    case app::CmdSetAlias: ShowAliasOverlay(s); break;
    case app::CmdVfsExtractSelected: VfsExtractSelectionTo(s); break;
    case app::CmdStageToTray: StageSelection(s); break;
    case app::CmdCloudKeep: RunCloudPin(s, fs::CloudPinAction::Keep); break;
    case app::CmdCloudFree: RunCloudPin(s, fs::CloudPinAction::Free); break;
    case app::CmdAdvancedSearch: ShowAdvancedSearch(s); break;
    case app::CmdRestoreRecycle: RestoreSelected(s); break;
    case app::CmdRestoreAllRecycle: RestoreAllRecycle(s); break;
    case app::CmdEmptyRecycle: EmptyRecycleBin(s); break;
    case app::CmdOpenRecycle: NavigateTo(s, app::MakeRecyclePath()); break;
    case app::CmdSelectAll: {
        app::Tab* tab = ActiveTab(s);
        if (!tab) break;
        std::vector<int> matches;
        app::CollectFilterMatches(*tab, &s.places, matches);
        tab->SelectIndices(matches);
        if (tab->selected_index >= 0) EnsureRowVisible(s, *tab, tab->selected_index);
        break;
    }
    case app::CmdInvertSelection: {
        app::Tab* tab = ActiveTab(s);
        if (!tab) break;
        std::vector<int> matches;
        app::CollectFilterMatches(*tab, &s.places, matches);
        tab->InvertIndices(matches);
        if (tab->selected_index >= 0) EnsureRowVisible(s, *tab, tab->selected_index);
        break;
    }
    case app::CmdSelectWildcard:
        ShowWildcardSelect(s);
        break;
    case app::CmdProperties: {
        // Shell properties on the ops open thread. A multi-selection opens one
        // merged sheet (like Explorer) instead of the focused item's sheet.
        std::vector<std::wstring> paths;
        if (const app::Tab* pc_tab = ActiveTab(s)) {
            if (std::wstring id = PcDeviceShellId(*pc_tab, pc_tab->SelectedIndices()); !id.empty()) {
                RunDeviceVerb(s, {std::move(id)}, L"properties");  // the phone itself
                break;
            }
        }
        if (const app::Tab* device_tab = ActiveTab(s); IsDeviceTab(device_tab)) {
            // A phone item's own property sheet, from the shell host.
            RunDeviceVerb(s, SelectedShellIds(*device_tab), L"properties");
            break;
        }
        if (const app::Tab* tab = ActiveTab(s); tab && (IsRecycleTab(tab) || app::RecycleSelectionOf(*tab) != app::RecycleSelection::None) && tab->snapshot) {
            for (int index : tab->SelectedIndices()) {
                if (index < 0 || index >= static_cast<int>(tab->EntryCount())) continue;
                const fs::DirEntry entry = tab->EntryAt(static_cast<size_t>(index));
                const std::wstring& full = entry.recycle_path.empty() ? entry.full_path : entry.recycle_path;
                if (!full.empty()) paths.push_back(ClipboardPath(full));
            }
        } else if (tab) {
            // Focused item first so single-sheet fallbacks show what the user right-clicked.
            const std::wstring focused = SelectedFullPath(s);
            if (!focused.empty()) paths.push_back(ClipboardPath(focused));
            for (const auto& full : SelectedFullPaths(*tab)) {
                if (full != focused) paths.push_back(ClipboardPath(full));
            }
        }
        if (!paths.empty()) s.ops.ShowProperties(paths);
        break;
    }
    case app::CmdOpenTerminal: {
        const std::wstring target = TerminalTarget(s);
        if (!target.empty()) s.ops.OpenTerminal(ClipboardPath(target));
        break;
    }
    case app::CmdCopyPath: {
        // Item menu copies the selection; background menu copies the folder.
        app::Tab* tab = ActiveTab(s);
        if (tab && tab->SelectedCount() > 0) {
            CopySelectedPath(s);
            break;
        }
        std::wstring full = tab ? tab->current_path : L"";
        if (!full.empty())
            ops::WriteClipboardText(fs::IsDevicePath(full) ? DeviceFriendlyPath(full) : ClipboardPath(full));
        break;
    }
    case app::CmdUndo:
        if (s.ops.CanUndo()) s.ops.Undo();
        break;
    case app::CmdNewFolder: CreateNewItem(s, true); break;
    case app::CmdNewTextFile: CreateNewItem(s, false); break;
    case app::CmdNewMarkdownFile: CreateNewMarkdown(s); break;
    case app::CmdTags: {
        POINT point{};
        GetCursorPos(&point);
        ShowTagPicker(s, point);
        break;
    }
    case app::CmdCustomizeToolbar:
        ShowToolbarCustomize(s);
        break;
    case app::CmdShortcutHelp:
        ui::ShowShortcutHelp(s.hwnd, s.darkMode, s.accentColor);
        break;
    case app::CmdColumnLayout:
        ToggleColumnLayout(s,-1);
        break;
    case app::CmdDetailsPanel:
        s.showDetailsPanel = !s.showDetailsPanel;
        s.renderer.SetDetailsPanelVisible(s.showDetailsPanel, true);
        break;
    case app::CmdLayoutSingle: ApplyLayoutPreset(s, app::LayoutPreset::Single); break;
    case app::CmdLayoutTwoVertical: ApplyLayoutPreset(s, app::LayoutPreset::TwoVertical); break;
    case app::CmdLayoutTwoHorizontal: ApplyLayoutPreset(s, app::LayoutPreset::TwoHorizontal); break;
    case app::CmdLayoutThree: ApplyLayoutPreset(s, app::LayoutPreset::Three); break;
    case app::CmdLayoutFourGrid: ApplyLayoutPreset(s, app::LayoutPreset::FourGrid); break;
    case app::CmdCopyToTarget: TransferToTarget(s, false); break;
    case app::CmdMoveToTarget: TransferToTarget(s, true); break;
    case app::CmdPinWorkspace: {
        std::wstring root = PinCandidate(s);
        if (!root.empty() && !fs::IsVirtualPath(root)) {
            if (s.places.FindWorkspace(root) >= 0) {
                s.places.UnpinWorkspace(root);
            } else {
                s.places.PinWorkspace(root, L"", static_cast<int>(WorkspaceLayoutOf(s)), CollectPanePaths(s),
                                      CollectPaneViews(s));
            }
        }
        break;
    }
    case app::CmdPinNetwork: {
        std::wstring root = PinCandidate(s);
        if (root.empty()) {
            app::Tab* tab = ActiveTab(s);
            if (tab) root = tab->current_path;
        }
        if (IsUncPath(root)) {
            s.places.PinNetwork(root, L"");
            RequestUncProbe(s, root);
            RefreshNetworkPages(s);  // a 最近访问 / 局域网设备 row moves up to 已固定
        }
        break;
    }
    case app::CmdSearchAll: {
        const auto q = app::ParseOmnibarQuery(s.paletteQuery, false);
        if (q.needle.empty()) break;
        NavigateTo(s, app::MakeSearchPath(q.needle));
        break;
    }
    case app::CmdInstallFullIndex:
        s.index.RequestInstallService();
        break;
    case app::CmdSettings:
        OpenSettingsTab(s, ui::kSettingsHome);
        break;
    case app::CmdExitPulse:
        PostMessageW(s.hwnd, WM_EXIT_PULSE, 0, 0);
        break;
    case app::CmdSettingsContextMenu:
        OpenSettingsTab(s, 2);
        break;
    default:
            if (cmd >= app::CmdIndexBase) {
                const int idx = cmd - app::CmdIndexBase;
                if (idx >= 0 && idx < static_cast<int>(s.paletteHits.size())) {
                    const auto& hit = s.paletteHits[static_cast<size_t>(idx)];
                    if (hit.is_dir) NavigateTo(s, hit.path);
                    else if (IsExtensionPackageFilePath(hit.path) && OpenExtensionPackageInStore(s, hit.path)) {
                        RecordRecentOpen(s, hit.path, app::PlaceItemKind::File);
                    } else {
                        s.ops.OpenWith(hit.path);
                        RecordRecentOpen(s, hit.path, app::PlaceItemKind::File);
                    }
                }
        } else if (cmd >= app::CmdRecentBase) {
            const int idx = cmd - app::CmdRecentBase;
            const auto recent = s.places.RecentFolderPaths();
            if (idx >= 0 && idx < static_cast<int>(recent.size()))
                NavigateTo(s, recent[static_cast<size_t>(idx)]);
        }
        break;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool ClipboardHasFiles() {
    return ops::ClipboardHasPasteableFiles();
}

void ApplyWorkspacePinLabel(std::vector<ui::FluentMenuItem>& items, AppState& s) {
    const std::wstring root = PinCandidate(s);
    const bool pinned = !root.empty() && !fs::IsVirtualPath(root) &&
        s.places.FindWorkspace(root) >= 0;
    for (auto& item : items) {
        if (item.command != app::CmdPinWorkspace) continue;
        item.text = pinned ? l10n::Get(l10n::StringId::UnpinWorkspace)
                           : l10n::Get(l10n::StringId::PinWorkspace);
        break;
    }
}

namespace {
ui::FluentMenuItem VerbRow(int command, std::wstring text, const wchar_t* glyph) {
    ui::FluentMenuItem item;
    item.command = command;
    item.text = std::move(text);
    item.glyph = glyph;
    item.enabled = true;
    return item;
}

void EraseCommand(std::vector<ui::FluentMenuItem>& items, int command) {
    std::erase_if(items, [command](const ui::FluentMenuItem& item) { return item.command == command; });
}

bool HasCommand(const std::vector<ui::FluentMenuItem>& items, int command) {
    return std::any_of(items.begin(), items.end(), [command](const ui::FluentMenuItem& item) { return item.command == command; });
}

// 固定到网络 pins what CmdPinNetwork would: a share or a folder on one that is
// not pinned yet. Elsewhere (local folders, phones, Pulse views) it did
// nothing, so it is not offered.
bool CanPinNetwork(AppState& s) {
    const std::wstring root = PinCandidate(s);
    return fs::IsUncPath(root) && s.places.FindNetwork(root) < 0;
}

// Drives, shares and network locations get their own verbs (弹出, 断开连接,
// 解锁, 映射网络驱动器, 取消固定) instead of the file ones, as in Explorer.
void AdaptItemMenu(AppState& s, std::vector<ui::FluentMenuItem>& items, const app::SelectionCaps& caps) {
    if (TerminalTarget(s).empty()) EraseCommand(items, app::CmdOpenTerminal);
    if (!CanPinNetwork(s)) EraseCommand(items, app::CmdPinNetwork);
    if (caps.kind == app::SelectionKind::Files) {
        // Several files: the strip's 重命名 opens the batch rename dialog, so
        // the button says so instead of promising a single in-place edit.
        const app::Tab* tab = ActiveTab(s);
        if (tab && tab->SelectedCount() >= 2) {
            for (auto& item : items)
                for (auto& button : item.quick_swatches)
                    if (button.command == app::CmdRename && !button.label.empty())
                        button.label = l10n::Get(l10n::StringId::BatchRename);
        }
        return;
    }
    if (caps.kind == app::SelectionKind::None) return;
    if (caps.kind == app::SelectionKind::Launchers) {
        // Program icons in This PC: opening the program is all they do. A
        // phone keeps 属性; its other rows are the shell's, from the host.
        const app::Tab* pc_tab = ActiveTab(s);
        const bool phone = pc_tab && !PcDeviceShellId(*pc_tab, pc_tab->SelectedIndices()).empty();
        std::erase_if(items, [phone](const ui::FluentMenuItem& item) {
            return item.command != app::CmdOpen && !(phone && item.command == app::CmdProperties);
        });
        for (auto& item : items) item.separator_after = false;
        return;
    }
    // The 剪切 / 复制 / 删除 / 重命名 strip keeps what this selection allows.
    for (auto it = items.begin(); it != items.end(); ++it) {
        if (it->command != app::CmdNone || it->quick_swatches.empty()) continue;
        std::erase_if(it->quick_swatches, [&](const ui::FluentMenuSwatch& button) {
            return (button.command == app::CmdCut && !caps.cut) || (button.command == app::CmdCopy && !caps.copy) ||
                (button.command == app::CmdDelete && !caps.del) || (button.command == app::CmdRename && !caps.rename);
        });
        if (it->quick_swatches.empty()) {
            if (it != items.begin()) std::prev(it)->separator_after = true;
            items.erase(it);
        }
        break;
    }
    EraseCommand(items, app::CmdTags);  // the swatch strip and 标签...
    EraseCommand(items, app::CmdBatchRename);
    EraseCommand(items, app::CmdGroupIntoFolder);
    EraseCommand(items, app::CmdDissolveFolder);
    if (caps.kind == app::SelectionKind::Device) {
        // A phone item: what Explorer offers for it. Pulse's own path-based
        // features (pins, aliases, terminal, history, zip) need a real path.
        for (int command : {app::CmdOpenTerminal, app::CmdPinWorkspace, app::CmdPinQuickAccess,
                            app::CmdUnpinQuickAccess, app::CmdPinNetwork, app::CmdViewRecentChanges,
                            app::CmdCompareSideBySide, app::CmdSetAlias, app::CmdStageToTray,
                            app::CmdCompressZip, app::CmdOpenPath, app::CmdCloudKeep, app::CmdCloudFree})
            EraseCommand(items, command);
        return;
    }
    if (caps.kind == app::SelectionKind::Vfs) {
        // Items inside an archive: 解压所选到… under 打开. Pulse's path-based
        // features (pins, aliases, terminal, history, zip, cloud) need a real path.
        for (int command : {app::CmdOpenTerminal, app::CmdPinWorkspace, app::CmdPinQuickAccess,
                            app::CmdUnpinQuickAccess, app::CmdPinNetwork, app::CmdViewRecentChanges,
                            app::CmdCompareSideBySide, app::CmdSetAlias, app::CmdStageToTray,
                            app::CmdCompressZip, app::CmdOpenPath, app::CmdCloudKeep, app::CmdCloudFree,
                            app::CmdProperties})
            EraseCommand(items, command);
        auto at = std::find_if(items.begin(), items.end(),
                               [](const ui::FluentMenuItem& item) { return item.command == app::CmdOpen; });
        auto row = VerbRow(app::CmdVfsExtractSelected, l10n::Get(l10n::StringId::VfsExtractSelectedTo),
                           ui::command_icons::kGlyphExtractSel);
        if (at == items.end()) {
            row.separator_after = !items.empty();
            items.insert(items.begin(), std::move(row));
        } else {
            row.separator_after = at->separator_after;  // it joins 打开's group
            at->separator_after = false;
            items.insert(std::next(at), std::move(row));
        }
        return;
    }
    std::vector<ui::FluentMenuItem> verbs;
    const app::Tab* tab = ActiveTab(s);
    if (caps.kind == app::SelectionKind::Drives && tab) {
        EraseCommand(items, app::CmdPinNetwork);
        if (caps.all_locked) {
            for (int command : {app::CmdOpenInNewTab, app::CmdOpenNativeExplorer, app::CmdPinWorkspace, app::CmdViewRecentChanges,
                                app::CmdPinQuickAccess, app::CmdUnpinQuickAccess})
                EraseCommand(items, command);
        }
        const std::vector<SelectedDrive> drives = SelectedDrives(*tab);
        if (drives.size() == 1) {
            const SelectedDrive& drive = drives.front();
            if (drive.locked)
                verbs.push_back(VerbRow(app::CmdUnlockDrive, l10n::Get(l10n::StringId::UnlockDrive).c_str(), L"\xE785"));
            if (app::DriveEjectable(drive.root, drive.type))
                verbs.push_back(VerbRow(app::CmdEjectDrive, l10n::Get(l10n::StringId::Eject).c_str(), app::EjectGlyph()));
            if (drive.type == DRIVE_REMOTE)
                verbs.push_back(VerbRow(app::CmdDisconnectDrive,
                                        l10n::Get(l10n::StringId::DisconnectNetworkDrive).c_str(), L"\xE8CD"));
        }
    } else if (caps.kind == app::SelectionKind::NetworkShares) {
        const std::wstring share = SelectedShare(s);
        if (!share.empty())
            verbs.push_back(VerbRow(app::CmdMapNetworkDrive, l10n::Get(l10n::StringId::MapNetworkDrive).c_str(), L"\xE8CE"));
        // 钉为网络位置 stays reachable under the 标准 menu preset here.
        if (!share.empty() && s.places.FindNetwork(share) < 0 && !HasCommand(items, app::CmdPinNetwork))
            verbs.push_back(VerbRow(app::CmdPinNetwork, l10n::Get(l10n::StringId::PinNetwork).c_str(),
                                    ui::command_icons::kGlyphPinNetwork));
    } else if (caps.kind == app::SelectionKind::NetworkPlaces) {
        // NetHood shortcuts are local .lnk files: don't offer actions that would
        // accidentally pin the shortcut file as a workspace or Quick Access.
        EraseCommand(items, app::CmdPinWorkspace);
        EraseCommand(items, app::CmdPinQuickAccess);
        EraseCommand(items, app::CmdUnpinQuickAccess);
        if (caps.any_network_pin) {
            verbs.push_back(VerbRow(app::CmdUnpinNetwork, l10n::Get(l10n::StringId::Unpin), L"\xE77A"));
            // 重命名: Pulse's name for one pin (the share itself is not renamed).
            if (!SelectedNetworkPin(s).empty()) {
                EraseCommand(items, app::CmdRename);
                verbs.push_back(VerbRow(app::CmdRenameNetwork, l10n::Get(l10n::StringId::Rename), L"\xE8AC"));
            }
            EraseCommand(items, app::CmdPinNetwork);
        } else {
            const auto paths = tab ? SelectedFullPaths(*tab) : std::vector<std::wstring>{};
            if (std::none_of(paths.begin(), paths.end(), [](const std::wstring& path) { return fs::IsUncPath(path); }))
                EraseCommand(items, app::CmdPinNetwork);
            else if (!HasCommand(items, app::CmdPinNetwork))  // 最近访问 / 局域网设备 rows, any menu preset
                verbs.push_back(VerbRow(app::CmdPinNetwork, l10n::Get(l10n::StringId::PinNetwork).c_str(),
                                        ui::command_icons::kGlyphPinNetwork));
        }
        if (!SelectedShare(s).empty())
            verbs.push_back(VerbRow(app::CmdMapNetworkDrive, l10n::Get(l10n::StringId::MapNetworkDrive).c_str(), L"\xE8CE"));
        if (tab) {
            // 网络驱动器 rows: 断开连接, as on This PC.
            const std::vector<SelectedDrive> drives = SelectedDrives(*tab);
            if (drives.size() == 1 && drives.front().type == DRIVE_REMOTE)
                verbs.push_back(VerbRow(app::CmdDisconnectDrive,
                                        l10n::Get(l10n::StringId::DisconnectNetworkDrive).c_str(), L"\xE8CD"));
            if (SelectionHasNetworkRecent(*tab))
                verbs.push_back(VerbRow(app::CmdForgetNetworkRecent,
                                        l10n::Get(l10n::StringId::NetworkForgetRecent).c_str(), L"\xE711"));
        }
    }
    if (verbs.empty()) return;
    verbs.back().separator_after = true;
    // Right after 打开.
    auto open = std::find_if(items.begin(), items.end(),
                             [](const ui::FluentMenuItem& item) { return item.command == app::CmdOpen; });
    items.insert(open == items.end() ? items.begin() : open + 1, verbs.begin(), verbs.end());
}

// A selection of Cloud Files entries (OneDrive, WPS网盘, ...) gets
// 始终保留在此设备上 / 释放空间 right after 打开, as Explorer does. Each greys
// out when it would change nothing for any selected item.
void AppendCloudPinCommands(const app::Tab& tab, const std::vector<std::wstring>& paths,
                            std::vector<ui::FluentMenuItem>& items) {
    if (paths.size() != tab.SelectedCount() || !app::AreCloudFilesPaths(paths)) return;
    bool can_keep = false, can_free = false, all_remote_files = true;
    for (int index : tab.SelectedIndices()) {
        if (index < 0 || index >= static_cast<int>(tab.EntryCount())) continue;
        const fs::DirEntry entry = tab.EntryAt(static_cast<size_t>(index));
        const fs::CloudState state = fs::CloudStateFromAttrs(entry.attrs);
        can_keep |= state != fs::CloudState::Pinned;
        can_free |= state != fs::CloudState::Online;
        all_remote_files &= !entry.is_dir && fs::IsCloudPlaceholder(entry.attrs);
    }
    ui::FluentMenuItem keep = VerbRow(app::CmdCloudKeep, l10n::Get(l10n::StringId::CloudKeepOnDevice), L"\xE718");
    keep.enabled = can_keep;
    ui::FluentMenuItem release = VerbRow(app::CmdCloudFree, l10n::Get(l10n::StringId::CloudFreeUpSpace), L"\xE753");
    release.enabled = can_free;
    release.separator_after = true;
    auto open = std::find_if(items.begin(), items.end(),
                             [](const ui::FluentMenuItem& item) { return item.command == app::CmdOpen; });
    if (open != items.end()) {
        open->separator_after = true;
        // 打开 is the user asking for the content: the sync engine downloads it
        // first, so say so (design: 打开 · 会先下载).
        if (all_remote_files && open->shortcut.empty())
            open->shortcut = l10n::Get(l10n::StringId::CloudOpenDownloadsFirst);
    }
    const ui::FluentMenuItem rows[] = {std::move(keep), std::move(release)};
    items.insert(open == items.end() ? items.begin() : open + 1, std::begin(rows), std::end(rows));
}
} // namespace

std::vector<ui::FluentMenuItem> BuildFinderItemMenu(
        AppState& s, bool can_undo, const std::wstring& undo_label) {
    if (IsRecycleTab(ActiveTab(s)))
        return app::BuildRecycleItemMenu(can_undo, undo_label);
    bool folder = false;
    if (const app::Tab* tab = ActiveTab(s); tab && tab->snapshot) {
        for (int index : tab->SelectedIndices()) {
            if (index >= 0 && index < static_cast<int>(tab->EntryCount()) &&
                tab->EntryAt(static_cast<size_t>(index)).is_dir) {
                folder = true;
                break;
            }
        }
    }
    const bool native_explorer = NativeExplorerRequestForTab(ActiveTab(s), app::CmdOpenNativeExplorer).has_value();
    std::vector<ui::FluentMenuItem> items = app::BuildItemMenu(can_undo, undo_label, folder,
                                                               native_explorer,
                                                               static_cast<ui::SwatchButtonStyle>(
                                                                   s.appPrefs.context_menu_icon_style));
    if (const auto* tab = ActiveTab(s))
        app::AppendRecentChangesCommand(items, app::RecentChangesMenuPath(*tab, false));
    ApplyWorkspacePinLabel(items, s);
    AppendQuickAccessCommand(s, items, QuickAccessTargets(ActiveTab(s), false));
    const std::vector<std::wstring> paths = ActiveTab(s)
        ? SelectedFullPaths(*ActiveTab(s)) : std::vector<std::wstring>{};
    // The color row shows the favorite tags, in slot order (Alt+1..9).
    ui::FluentMenuItem quick_tags;
    quick_tags.command = app::CmdTags;
    for (int slot = 1; slot <= app::kMaxFavoriteTags; ++slot) {
        const int index = s.places.FavoriteTagIndex(slot);
        if (index < 0) continue;
        const auto& tag = s.places.tags[static_cast<size_t>(index)];
        ui::FluentMenuSwatch swatch;
        swatch.command = app::CmdTagBase + slot - 1;
        swatch.color = ui::HexColor(tag.rgb);
        const auto state = s.places.GetSelectionState(tag.id, paths);
        swatch.checked = state == app::TagSelectionState::All;
        swatch.mixed = state == app::TagSelectionState::Mixed;
        quick_tags.quick_swatches.push_back(std::move(swatch));
    }
    const auto picker = std::find_if(items.begin(), items.end(), [](const ui::FluentMenuItem& item) {
        return item.command == app::CmdTags;
    });
    if (!quick_tags.quick_swatches.empty()) items.insert(picker, std::move(quick_tags));
    // Search results mix folders, so offer "reveal in containing folder"
    // right after 打开 (item menus only; pointless in a real folder view).
    const app::Tab* tab = ActiveTab(s);
    std::wstring view_kind;
    if (tab && app::ParsePulsePath(tab->current_path, &view_kind, nullptr) &&
        view_kind == L"search") {
        ui::FluentMenuItem open_path;
        open_path.command = app::CmdOpenPath;
        open_path.text = l10n::Get(l10n::StringId::OpenPath);
        open_path.glyph = ui::command_icons::kGlyphOpenPath;
        items.insert(items.begin() + 1, std::move(open_path));
    }
    // 重复文件 tab (task 46 ④): 打开所在文件夹, 只保留这份, 按规则重新标 after 打开.
    if (tab && app::dup::IsDupTab(tab->current_path)) {
        ui::FluentMenuItem open_path = VerbRow(app::CmdOpenPath, l10n::Get(l10n::StringId::OpenPath),
                                               ui::command_icons::kGlyphOpenPath);
        ui::FluentMenuItem keep = VerbRow(app::CmdDupKeepThis, l10n::Get(l10n::StringId::DupFKeepThis), L"\xE73E");
        keep.enabled = app::dup::CanKeepSelected(s);
        ui::FluentMenuItem again = VerbRow(app::CmdDupReapplyRules, l10n::Get(l10n::StringId::DupFReapply), L"\xE72C");
        again.separator_after = true;
        const size_t at = items.empty() ? 0 : 1;
        items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), {std::move(open_path), std::move(keep), std::move(again)});
    }
    if (CanDissolveSelection(tab)) {
        ui::FluentMenuItem dissolve;
        dissolve.command = app::CmdDissolveFolder;
        dissolve.text = l10n::Get(l10n::StringId::UngroupFolder_2).c_str();
        dissolve.glyph = L"\xED25"; // open folder
        dissolve.shortcut = app::ShownShortcut(L"Ctrl+Shift+G");
        items.insert(items.begin() + 1, std::move(dissolve));
    }
    if (CanGroupSelection(tab)) {
        ui::FluentMenuItem group;
        group.command = app::CmdGroupIntoFolder;
        group.text = l10n::Get(l10n::StringId::NewFolderWithSelection_2).c_str();
        group.glyph = ui::command_icons::kGlyphGroupFolder;
        group.shortcut = app::ShownShortcut(L"Ctrl+G");
        items.insert(items.begin() + 1, std::move(group));
    }
    // 别名: one real item can take a display name (after 复制路径).
    if (tab && tab->SelectedCount() == 1 && !fs::IsVirtualPath(tab->current_path) && !IsRecycleTab(tab)) {
        ui::FluentMenuItem alias;
        alias.command = app::CmdSetAlias;
        alias.text = l10n::Get(l10n::StringId::SetAliasEllipsis);
        alias.glyph = L"\xE8EC";  // tag
        alias.shortcut = app::ShownShortcut(L"Shift+F2");
        auto at = std::find_if(items.begin(), items.end(),
            [](const ui::FluentMenuItem& item) { return item.command == app::CmdCopyPath; });
        items.insert(at == items.end() ? items.end() : std::next(at), std::move(alias));
    }
    // 文件夹外观: one folder's own card cover, while folder cards are on (after 设置别名).
    if (s.appPrefs.folder_card_style && tab && tab->SelectedCount() == 1 && !fs::IsVirtualPath(tab->current_path) &&
        !IsRecycleTab(tab)) {
        const auto picked = tab->SelectedIndices();
        if (!picked.empty() && picked[0] >= 0 && picked[0] < static_cast<int>(tab->EntryCount()) &&
            tab->EntryAt(static_cast<size_t>(picked[0])).is_dir) {
            const std::wstring look_folder = EntryFullPath(*tab, picked[0]);
            if (!look_folder.empty()) {
                auto at = std::find_if(items.begin(), items.end(),
                    [](const ui::FluentMenuItem& item) { return item.command == app::CmdSetAlias; });
                items.insert(at == items.end() ? items.end() : std::next(at),
                             BuildFolderLookMenu(app::FolderLookStore::Instance().Find(look_folder),
                                                 app::FolderLookStore::Instance().Cover(look_folder)));
            }
        }
    }
    // 设为文件夹封面: a picture, as the card cover of the folder it is in (after 设置别名).
    {
        std::wstring picture;
        const std::wstring cover_folder = CoverFolderOfSelection(s, &picture);
        if (!cover_folder.empty()) {
            ui::FluentMenuItem cover;
            cover.command = app::CmdFolderCoverFromPicture;
            const bool is_cover = app::FolderLookStore::Instance().Cover(cover_folder) == picture;
            cover.text = l10n::Get(is_cover ? l10n::StringId::FolderCoverClear : l10n::StringId::FolderCoverSet);
            cover.glyph = L"\xE8B9";  // picture
            auto at = std::find_if(items.begin(), items.end(),
                [](const ui::FluentMenuItem& item) { return item.command == app::CmdSetAlias; });
            if (at == items.end())
                at = std::find_if(items.begin(), items.end(),
                    [](const ui::FluentMenuItem& item) { return item.command == app::CmdCopyPath; });
            items.insert(at == items.end() ? items.end() : std::next(at), std::move(cover));
        }
    }
    // 加入暂存区: stage without the clipboard (after 复制路径 / 设置别名).
    if (tab && tab->SelectedCount() > 0 && !IsRecycleTab(tab) && SelectionCapsOf(s).copy) {
        ui::FluentMenuItem stage;
        stage.command = app::CmdStageToTray;
        stage.text = l10n::Get(l10n::StringId::CtxAddToTray);
        stage.glyph = L"\xE8A1";  // 暂存区 (Tray); the package is 增强包's
        stage.shortcut = app::ShownShortcut(L"Ctrl+Shift+S");
        auto at = std::find_if(items.begin(), items.end(), [](const ui::FluentMenuItem& item) {
            return item.command == app::CmdSetAlias || item.command == app::CmdCopyPath;
        });
        if (at != items.end() && at->command == app::CmdCopyPath) {
            auto alias = std::next(at);
            if (alias != items.end() && alias->command == app::CmdSetAlias) at = alias;
        }
        items.insert(at == items.end() ? items.end() : std::next(at), std::move(stage));
    }
    // 在另一栏打开: one folder, with another pane on this tab; after 在新标签页打开.
    // (复制到 / 移动到目标栏 left this menu: 复制到 / 移动到 ▸ lists the panes.)
    if (tab && tab->snapshot && tab->SelectedCount() == 1 && !IsRecycleTab(tab) && OtherPaneForOpen(s)) {
        const auto selected = tab->SelectedIndices();
        if (!selected.empty() && selected[0] >= 0 && selected[0] < static_cast<int>(tab->EntryCount()) &&
            tab->EntryAt(static_cast<size_t>(selected[0])).is_dir && !EntryFullPath(*tab, selected[0]).empty()) {
            ui::FluentMenuItem other;
            other.command = app::CmdOpenInOtherPane;
            other.text = l10n::Get(l10n::StringId::OpenInOtherPane);
            other.glyph = ui::command_icons::kGlyphMoveToPane;
            auto at = std::find_if(items.begin(), items.end(),
                [](const ui::FluentMenuItem& item) { return item.command == app::CmdOpenInNewTab; });
            items.insert(at == items.end() ? at : std::next(at), std::move(other));
        }
    }
    if (tab && tab->SelectedCount() >= 2) {
        ui::FluentMenuItem batch;
        batch.command = app::CmdBatchRename;
        batch.text = l10n::Get(l10n::StringId::BatchRename);
        batch.glyph = ui::command_icons::kGlyphBatchRename;
        batch.shortcut = app::ShownShortcut(L"Ctrl+Shift+R");
        items.insert(items.begin() + 1, std::move(batch));
    }
    if (tab && SideBySideFolders(*tab).size() == 2) {
        ui::FluentMenuItem compare;
        compare.command = app::CmdCompareSideBySide;
        compare.text = l10n::Get(l10n::StringId::CompareSideBySide);
        compare.glyph = ui::command_icons::kGlyphCompare;
        items.insert(items.begin() + 1, std::move(compare));
    }
    if (tab) AdaptItemMenu(s, items, app::ComputeSelectionCaps(*tab, &s.places));
    if (tab) AppendCloudPinCommands(*tab, paths, items);
    return items;
}

// Lowercased common extension of the selection; "" for folders / mixed types.
std::wstring CommonExtension(const app::Tab& tab,
                                    const std::vector<int>& indices) {
    if (!tab.snapshot) return L"";
    std::wstring ext;
    for (int index : indices) {
        if (index < 0 || index >= static_cast<int>(tab.EntryCount())) return L"";
        const fs::DirEntry& e = tab.EntryAt(static_cast<size_t>(index));
        if (e.is_dir) return L"";
        const auto pos = e.name.find_last_of(L'.');
        if (pos == std::wstring::npos || pos == 0 || pos + 1 >= e.name.size()) return L"";
        std::wstring one = e.name.substr(pos);
        for (auto& c : one) c = static_cast<wchar_t>(std::towlower(c));
        if (ext.empty()) ext = std::move(one);
        else if (ext != one) return L"";
    }
    return ext;
}

bool IsDriveRootPath(std::wstring path) {
    path = pulse::path::StripExtendedPathPrefix(path);
    if (path.size() >= 2 && path[1] == L':') {
        if (path.size() == 2) return true;
        if (path.size() == 3 && (path[2] == L'\\' || path[2] == L'/')) return true;
    }
    return false;
}

std::wstring StaticVerbKey(const app::Tab& tab, const std::vector<int>& indices) {
    const std::wstring ext = CommonExtension(tab, indices);
    if (!ext.empty()) return ext;
    if (!tab.snapshot || indices.empty()) return L"";
    bool all_dirs = true;
    bool all_drives = true;
    for (int index : indices) {
        if (index < 0 || index >= static_cast<int>(tab.EntryCount())) return L"";
        const fs::DirEntry& e = tab.EntryAt(static_cast<size_t>(index));
        if (!e.is_dir) {
            all_dirs = false;
            all_drives = false;
            break;
        }
        if (!IsDriveRootPath(EntryFullPath(tab, index))) all_drives = false;
    }
    if (!all_dirs) return L"";
    return all_drives ? std::wstring(ipc::kDriveVerbKey) : std::wstring(ipc::kFolderVerbKey);
}

namespace {
app::ShellCacheReaders& CacheReaders() {
    static app::ShellCacheReaders readers;
    return readers;
}
} // namespace

// Registry static verbs are read off the UI thread and cached per extension;
// the reader posts WM_SHELL_VERBS back when done.
void PrefetchStaticVerbs(AppState& s, const std::wstring& ext) {
    // A cached type is read again now and then: verbs under its own ProgID are
    // outside the registry watch (ShellMenuWatchKeys).
    if (!s.context_menu.RequestStaticPrefetch(ext) &&
        !s.context_menu.RequestStaticRevalidate(ext, GetTickCount64()))
        return;
    HWND hwnd = ServiceWindow(s);
    const uint32_t cache_generation = s.context_menu.cache_generation();
    CacheReaders().Start([hwnd, ext, cache_generation](std::stop_token stop) {
        if (stop.stop_requested()) return;
        auto verbs = app::EnumerateStaticVerbs(ext);
        if (stop.stop_requested()) return;
        app::ResolveStaticVerbIcons(verbs);
        if (stop.stop_requested()) return;
        auto* result = new ShellVerbsResult{ ext, std::move(verbs), cache_generation };
        if (!PostMessageW(hwnd, WM_SHELL_VERBS, 0, reinterpret_cast<LPARAM>(result)))
            delete result;
    });
}

void StartShellRegistryWatch(HWND hwnd) {
    if (g_shell_watcher.running()) return;
    g_shell_watcher.Start(app::ShellMenuWatchKeys(), [hwnd] {
        PostMessageW(hwnd, WM_SHELL_CACHE_INVALIDATE, 0, 0);
    });
}

void StopShellRegistryWatch() {
    g_shell_watcher.Stop();
    ++g_shell_seed_generation;
    CacheReaders().Stop();
}

void SeedShellVerbCache(AppState& s) {
    HWND hwnd = ServiceWindow(s);
    // A newer seed supersedes this one; stop instead of piling up readers.
    const uint32_t generation = ++g_shell_seed_generation;
    const uint32_t cache_generation = s.context_menu.cache_generation();
    CacheReaders().Start([hwnd, generation, cache_generation](std::stop_token stop) {
        // Re-reading up to 400 types costs about 2 s of CPU right at startup
        // (and after every Classes change), when the first screen of
        // thumbnails is decoding: background CPU and I/O priority lets those
        // go first. The reader ends after this job, so no END call.
        SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
        // The cache file can be megabytes: read and parse it here, never on
        // the UI thread, which only merges the result (WM_SHELL_VERB_SEED).
        if (stop.stop_requested()) return;
        auto seed = std::make_unique<ShellVerbSeed>();
        seed->generation = generation;
        if (!app::LoadMachineStaticVerbCache(seed->machine) || seed->machine.empty()) return;
        std::vector<std::wstring> extensions;
        extensions.reserve(seed->machine.size());
        for (const auto& [ext, verbs] : seed->machine) extensions.push_back(ext);
        if (stop.stop_requested() || g_shell_seed_generation.load() != generation) return;
        if (!PostMessageW(hwnd, WM_SHELL_VERB_SEED, 0, reinterpret_cast<LPARAM>(seed.get())))
            return;
        seed.release();
        // Posted after the seed, so the merge always lands first.
        size_t n = 0;
        for (const auto& ext : extensions) {
            // The window goes away on exit: stop rather than keep resolving
            // icons while the process tears down.
            if (stop.stop_requested() || n++ > 400 || g_shell_seed_generation.load() != generation || !IsWindow(hwnd))
                break;
            auto verbs = app::EnumerateStaticVerbs(ext);
            if (stop.stop_requested()) return;
            app::ResolveStaticVerbIcons(verbs);
            if (stop.stop_requested()) return;
            auto* result = new ShellVerbsResult{ ext, std::move(verbs), cache_generation };
            if (!PostMessageW(hwnd, WM_SHELL_VERBS, 0, reinterpret_cast<LPARAM>(result)))
                delete result;
        }
    });
}

void ApplyShellVerbSeed(AppState& s, ShellVerbSeed& seed) {
    // Caches were invalidated after this seed was read; its successor follows.
    if (seed.generation != g_shell_seed_generation.load()) return;
    s.context_menu.MergeStaticCache(std::move(seed.machine));
}

namespace {

std::wstring CtxLayoutBuild() {
    return std::wstring(PULSE_VERSION_STRING) + L"+" + PULSE_BUILD_ID;
}

// Writes ctx_layout.bin off the UI thread, 1.5 s after the last change, so a
// burst of right-clicks costs one write. Discard() drops a pending snapshot
// and abandons a write in progress: the registry changed and its rows may be
// stale (they are read again from the file, where fingerprints sort them out).
class CtxLayoutSaver {
public:
    ~CtxLayoutSaver() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        wake_.notify_one();
        if (worker_.joinable()) worker_.join();
    }
    void Schedule(app::CtxLayoutMap layout) {
        {
            std::lock_guard lock(mutex_);
            pending_ = std::move(layout);
            has_pending_ = true;
            due_ = GetTickCount64() + kDelayMs;
            if (!worker_.joinable()) worker_ = std::thread([this] { Run(); });
        }
        wake_.notify_one();
    }
    void Discard() {
        std::lock_guard lock(mutex_);
        has_pending_ = false;
        pending_.clear();
        ++epoch_;
    }
private:
    static constexpr uint64_t kDelayMs = 1500;
    void Run() noexcept {
        try {
            std::unique_lock lock(mutex_);
            for (;;) {
                if (!has_pending_ && !stopping_) {
                    wake_.wait(lock);
                    continue;
                }
                if (!has_pending_) return;
                const uint64_t now = GetTickCount64();
                // At exit the last snapshot is written at once.
                if (!stopping_ && now < due_) {
                    wake_.wait_for(lock, std::chrono::milliseconds(due_ - now));
                    continue;
                }
                app::CtxLayoutMap layout = std::move(pending_);
                pending_.clear();
                has_pending_ = false;
                const uint64_t epoch = epoch_;
                lock.unlock();
                app::SaveCtxLayoutFile(app::CtxLayoutCachePath(), CtxLayoutBuild(), layout,
                    app::CtxLayoutFingerprint, [this, epoch] {
                        std::lock_guard guard(mutex_);
                        return epoch == epoch_;
                    });
                lock.lock();
            }
        } catch (...) {
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread worker_;
    app::CtxLayoutMap pending_;
    bool has_pending_ = false;
    bool stopping_ = false;
    uint64_t due_ = 0;
    uint64_t epoch_ = 0;
};

CtxLayoutSaver g_ctx_layout_saver;

} // namespace

// A test instance keeps out of the user's profile: it reads and writes the
// layout only when its persistence is redirected (selftest builds) or
// PULSE_CTX_LAYOUT_PATH names a file.
static bool CtxLayoutPersists(const AppState& s) {
    if (!s.isolatedTest || s.isolatedTestPersist) return true;
    return GetEnvironmentVariableW(L"PULSE_CTX_LAYOUT_PATH", nullptr, 0) > 0;
}

void SeedCtxLayout(AppState& s) {
    // Without a loaded layout nothing is ever saved either.
    if (!CtxLayoutPersists(s)) return;
    HWND hwnd = ServiceWindow(s);
    const uint32_t generation = s.context_menu.cache_generation();
    CacheReaders().Start([hwnd, generation](std::stop_token stop) {
        // File read and ~30 registry queries per type: never on the UI thread.
        // An empty seed is posted too: it tells the UI the layout is loaded
        // and may be saved.
        if (stop.stop_requested()) return;
        auto seed = std::make_unique<CtxLayoutSeed>();
        seed->generation = generation;
        app::LoadCtxLayoutFile(app::CtxLayoutCachePath(), CtxLayoutBuild(),
                               app::CtxLayoutFingerprint, seed->layout);
        if (stop.stop_requested()) return;
        if (PostMessageW(hwnd, WM_CTX_LAYOUT_SEED, 0, reinterpret_cast<LPARAM>(seed.get())))
            seed.release();
    });
}

void ApplyCtxLayoutSeed(AppState& s, CtxLayoutSeed& seed) {
    // Read before a registry change: the reload that change started follows.
    if (seed.generation != s.context_menu.cache_generation()) return;
    s.context_menu.MergeComLayout(std::move(seed.layout));
    SaveCtxLayoutIfDirty(s);
}

void SaveCtxLayoutIfDirty(AppState& s) {
    if (!s.context_menu.com_layout_loaded() || !s.context_menu.TakeComLayoutDirty()) return;
    g_ctx_layout_saver.Schedule(s.context_menu.ComLayoutSnapshot());
}

void DiscardCtxLayoutSave() { g_ctx_layout_saver.Discard(); }

// Fired on WM_RBUTTONDOWN (prefetch) and again on menu open (no-op when the
// target is unchanged): pulse_shell starts building the COM menu while the
// Fluent menu fades in.
void StartCtxQuery(AppState& s, std::vector<std::wstring> paths,
                          bool background, const std::wstring& ext) {
    // 网盘程序入口 rows (shell:::{CLSID}) are programs, not files: no shell
    // verbs for them, and no leftover verbs of the previous target either.
    const size_t asked = paths.size();
    std::erase_if(paths, [](const std::wstring& path) { return std::wstring_view(path).starts_with(L"shell:::"); });
    if (asked > 0 && paths.empty()) {
        s.context_menu.Close();
        return;
    }
    s.context_menu.StartQuery(s.ctxMenuPrefs, s.hwnd, std::move(paths),
        background, ext, (GetKeyState(VK_SHIFT) & 0x8000) != 0,
        ClipboardPath, [&s](const std::wstring& extension) {
            // A phone's menu is the shell's own: no registry verbs to read.
            if (!std::wstring_view(extension).starts_with(kDeviceVerbKeyPrefix)) PrefetchStaticVerbs(s, extension);
        });
}

// Phone items go to the host as shell ids; their menu rows are cached apart
// from local files of the same type ("device:.jpg").
static bool DeviceCtxTarget(const app::Tab& tab, const std::vector<int>& indices,
                            std::vector<std::wstring>& paths, std::wstring& ext) {
    if (!IsDeviceTab(&tab)) return false;
    // Consume the whole selection or none. A stale index must not drop just
    // one of the requested rows and expose a command for the remainder.
    if (app::ReadDeviceSelectionRows(tab, indices, &paths) == app::DeviceSelectionAccess::Unavailable) {
        ext.clear();
        return true;  // Still a device selection: never retry its virtual paths as local files.
    }
    ext = std::wstring(kDeviceVerbKeyPrefix) + StaticVerbKey(tab, indices);
    return true;
}

void MaybePrefetchHoverCtxMenu(AppState& s) {
    if (s.context_menu.menu_open() || s.safeMode) return;
    if (s.hoverRow < 0) return;
    const ULONGLONG now = GetTickCount64();
    if (s.ctxHoverSince == 0 || now - s.ctxHoverSince < 150) return;
    app::Pane* pane = s.hoverPaneIndex >= 0 ? PaneAtSlot(s, s.hoverPaneIndex) : s.pane;
    app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
    // MTP/PTP shares a slow device connection with actual browsing and copies.
    // Leave its Shell verbs to explicit right-clicks, including This PC below.
    if (!tab || !tab->snapshot || fs::IsVirtualPath(tab->current_path) || IsDeviceTab(tab)) return;
    if (s.hoverRow >= tab->CountBound()) return;
    std::wstring path = EntryFullPath(*tab, s.hoverRow);
    if (path.empty() || path == s.ctxHoverPrefetched) return;
    // Speculative COM menu queries spin up dozens of shell-extension threads
    // that contend with the single head on mechanical HDDs and stall on
    // network/cloud/removable media. Defer until the user actually right-clicks.
    if (fs::IsUncPath(path) || fs::IsRemoteLikeDrive(path)) {
        s.ctxHoverPrefetched = path;
        return;
    }
    const wchar_t letter = fs::DriveLetterOf(path);
    if (letter) {
        const wchar_t root[4] = {letter, L':', L'\\', L'\0'};
        const UINT dtype = GetDriveTypeW(root);
        if (dtype != DRIVE_FIXED && dtype != DRIVE_RAMDISK) {
            s.ctxHoverPrefetched = path;
            return;
        }
        if (dtype == DRIVE_FIXED) {
            const auto seek = fs::CachedSeekPenalty(path);
            if (seek == fs::SeekPenalty::Spinning) {
                s.ctxHoverPrefetched = path;
                return;
            }
            if (seek == fs::SeekPenalty::Unknown && !fs::SeekPenaltyProbed(path)) {
                if (fs::TryBeginSeekPenaltyProbe(path)) {
                    s.worker.EnqueueIo([probe_root = std::wstring(root)] {
                        fs::ProbeSeekPenalty(probe_root);
                    });
                }
                return;
            }
        }
    }
    s.ctxHoverPrefetched = path;
    const bool selected = tab->IsSelected(s.hoverRow);
    const auto indices = selected ? tab->SelectedIndices() : std::vector<int>{s.hoverRow};
    // A selected drive can share a menu with a phone. Check the entire request
    // without looking up a Shell ID or asking the device registry.
    if (tab->current_path.empty() && std::any_of(indices.begin(), indices.end(), [&](int index) {
            return index >= 0 && static_cast<size_t>(index) < tab->EntryCount() &&
                   tab->EntryAt(static_cast<size_t>(index)).pc_device != 0;
        })) return;
    auto paths = selected ? SelectedFullPaths(*tab) : std::vector<std::wstring>{path};
    if (!paths.empty()) StartCtxQuery(s, std::move(paths), false, StaticVerbKey(*tab, indices));
}

// Drain Explorer-menu replies already sitting in the queue. COM handlers are
// slow on a cold load; the fast+complete path is: prefetch on mouse-down,
// reuse the last layout for this extension so mouse-up paints a full menu,
// then swap in this session's live ids when RSP_CTX_ITEMS lands.
void PumpShellMenuMessages(AppState& s) {
    MSG msg{};
    const HWND service_window = ServiceWindow(s);
    for (;;) {
        if (PeekMessageW(&msg, service_window, WM_SHELLCTX_ITEMS, WM_SHELLCTX_ITEMS, PM_REMOVE) ||
            PeekMessageW(&msg, service_window, WM_SHELL_VERBS, WM_SHELL_VERBS, PM_REMOVE) ||
            (s.hwnd && s.hwnd != service_window &&
             PeekMessageW(&msg, s.hwnd, WM_SHELLCTX_ITEMS, WM_SHELLCTX_ITEMS, PM_REMOVE))) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            continue;
        }
        break;
    }
}

void WaitForShellMenuReady(AppState& s) {
    s.context_menu.WaitUntilReady(s.hwnd, [&s] { PumpShellMenuMessages(s); });
}

void ScheduleFolderRefresh(AppState& s) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return;
    s.store.MarkDirty(tab->current_path);
    // Follows a shell verb, not F5: new files join the rows on screen (#13).
    RefreshActiveTab(s, RefreshReason::OperationCompleted);
    // Bandizip / 7-Zip often return from InvokeCommand before the archive
    // lands on disk; a second pass catches the late create. Unarmed UNC
    // panes poll once a second from the UI timer.
    s.context_menu.ScheduleFolderRefresh(GetTickCount64());
}

// Static verbs first (they were in the first frame), then COM items. A COM
// has_children header plus its following child rows become one nested entry
// (one-level flyout in the menu).
// First frame (BuildOpenDisplay): every predicted row, flat.
std::vector<ui::FluentMenuItem> ExplorerMenu(
    AppState& s, const std::vector<ui::FluentMenuItem>& base) {
    bool changed = false;
    auto display = s.context_menu.BuildOpenDisplay(s.ctxMenuPrefs, base, changed);
    if (changed) s.ctxMenuPrefs.SaveAsync();
    return display;
}

// Later answers are mapped onto the rows on screen, so no shown row moves;
// rows nobody predicted are appended at the bottom. ReplaceItems refuses
// anything else (a visible flyout whose rows changed), and the next answer or
// the next menu catches up.
void RefreshOpenCtxMenu(AppState& s, bool user_reflow) {
    if (!s.context_menu.menu_open() || !s.menu || !s.menu->IsOpen()) return;
    bool changed = false;
    const bool allow_growth = user_reflow || s.menu->CanPlaceLateRows();
    auto display = s.context_menu.ReconcileDisplay(s.ctxMenuPrefs, changed, GetTickCount64(), allow_growth, user_reflow);
    if (changed) s.ctxMenuPrefs.SaveAsync();
    const size_t rows = display.size();
    auto shown = display;
    if (s.menu->ReplaceItems(std::move(display), user_reflow)) {
        s.context_menu.CommitDisplay(std::move(shown));
        s.context_menu.NoteDisplayUpdate(rows, GetTickCount64());
    }
}

// Pinning and unpinning update the open menu as their confirmation.
static bool HandleCtxPinCommand(AppState& s, int cmd) {
    std::wstring text;
    bool top = false;
    if (!s.context_menu.TogglePin(s.ctxMenuPrefs, cmd, text, top)) return false;
    s.ctxMenuPrefs.SaveAsync();
    RefreshOpenCtxMenu(s, /*user_reflow=*/true);
    return true;
}

// Right-click on a row: 固定到第一层 / 收回「更多」, 隐藏, 在设置中查看.
static int CtxRowPopover(AppState& s, int pin_cmd, POINT pt) {
    std::wstring text;
    bool top = false;
    if (!s.context_menu.PinState(s.ctxMenuPrefs, pin_cmd, text, top)) return 0;
    auto row = [](int command, const std::wstring& label, const wchar_t* glyph) {
        ui::FluentMenuItem it;
        it.command = command;
        it.text = label;
        it.glyph = glyph;
        return it;
    };
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem head;
    head.heading = true;
    head.text = text;
    items.push_back(std::move(head));
    items.push_back(row(1, l10n::Get(top ? l10n::StringId::CtxMenuUnpin : l10n::StringId::CtxMenuPinTop),
                        top ? L"\xE77A" : L"\xE718"));
    items.back().glyph_row_pin = true;  // the menu's own drawn pin, not the font's
    items.push_back(row(2, l10n::Get(l10n::StringId::CtxMenuHide), L"\xED1A"));
    items.back().separator_after = true;
    items.push_back(row(3, l10n::Get(l10n::StringId::CtxMenuShowInSettings), L"\xE713"));
    ui::FluentMenu popover;
    if (!popover.Create(s.hwnd, &s.compositor, s.scale)) return 0;
    const int choice = popover.TrackPopup(pt, std::move(items));
    if (choice == 1) {
        HandleCtxPinCommand(s, pin_cmd);
    } else if (choice == 2 && s.context_menu.HidePinRow(s.ctxMenuPrefs, pin_cmd, text)) {
        s.ctxMenuPrefs.SaveAsync();
        s.notification_toast.Show(s.hwnd, l10n::Get(l10n::StringId::CtxMenuToastTitle),
                                  app::FoldFormat(l10n::Get(l10n::StringId::CtxMenuToastHidden), text));
        RefreshOpenCtxMenu(s, /*user_reflow=*/true);
    } else if (choice == 3) {
        return app::CmdSettingsContextMenu;
    }
    return 0;
}

static void InstallCtxPinHandlers(AppState& s) {
    s.menu->SetKeepOpenHandler([&s](int cmd) { return app::IsCtxPinCommand(cmd) && HandleCtxPinCommand(s, cmd); });
    s.menu->SetRowMenuHandler([&s](int pin_cmd, POINT pt) { return CtxRowPopover(s, pin_cmd, pt); });
}


constexpr UINT_PTR kColdSevenZipMenuTimer = 0x375A;
static void CALLBACK PollColdSevenZipMenu(HWND hwnd, UINT, UINT_PTR timer, DWORD) {
    auto* s = GetAppState(hwnd);
    if (!s || !s->context_menu.menu_open() || !s->menu || !s->menu->IsOpen()) {
        KillTimer(hwnd, timer);
        return;
    }
    if (!extensions::native::SevenZipMenuPreferencesReady()) return;
    if (s->context_menu.AppendDeferredBaseItems() && s->menu->CanPlaceLateRows()) RefreshOpenCtxMenu(*s);
    if (!s->context_menu.DeferredBaseItemsPending()) KillTimer(hwnd, timer);
}

// Right before TrackPopup: the input message that asked for the menu is the
// last one retrieved, so its time stamp starts the click-to-popup interval.
static void BeginCtxTiming(AppState& s, size_t rows, bool seeded) {
    const DWORD input = static_cast<DWORD>(GetMessageTime());
    s.context_menu.BeginTiming(static_cast<uint32_t>(GetTickCount() - input), rows, seeded,
                               GetTickCount64());
}

static void LogCtxTiming(AppState& s, int cmd) {
    app::CtxMenuTiming timing;
    if (!s.context_menu.TakeTiming(cmd >= app::CmdShellStaticBase, timing)) return;
    try {
        // %LOCALAPPDATA%\Pulse\logs\ctx-menu-<pid>.jsonl, written off the UI thread.
        static SearchRefreshLog sink(L"ctx-menu-", L"PULSE_CTX_TIMING_DIR");
        sink.Push(app::FormatCtxMenuTiming(timing, GetTickCount64()));
    } catch (...) {}
}

// Dispatch for the merged Explorer rows. Returns true when cmd was a shell
// row (or the menu was dismissed) and no built-in dispatch should run.
bool HandleShellMenuCommand(AppState& s, int cmd) {
    return s.context_menu.ExecuteShellCommand(cmd,
        [&s] { WaitForShellMenuReady(s); }, [&s] { ScheduleFolderRefresh(s); });
}

void ShowSidebarDriveMenu(AppState& s, std::wstring path, POINT screen_pt) {
    if (!IsDriveRootPath(path) || !EnsureMenu(s)) return;
    path = fs::NormalizePath(std::move(path));
    const std::wstring root = fs::DriveRootOf(path);
    if (root.empty()) return;
    const std::wstring shell_path = ClipboardPath(path);
    uint8_t drive_type = 0;
    bool drive_locked = false;
    for (const auto& entry : s.sidebar.drives) {
        if (_wcsicmp(fs::DriveRootOf(entry.path).c_str(), root.c_str()) == 0) {
            drive_type = entry.drive_type;
            drive_locked = entry.drive_locked;
            break;
        }
    }
    if (!drive_type) drive_type = static_cast<uint8_t>(GetDriveTypeW(root.c_str()));
    const bool ejectable = app::DriveEjectable(root, drive_type);
    const bool remote = drive_type == DRIVE_REMOTE;

    StartCtxQuery(s, {path}, false, std::wstring(ipc::kDriveVerbKey));
    s.context_menu.SeedComItemsFromCache();
    const bool seeded = s.context_menu.com_predicted();

    app::SidebarDriveMenuOptions opts;
    opts.locked = drive_locked;
    opts.ejectable = ejectable;
    opts.remote = remote;
    opts.workspace_pinned = s.places.FindWorkspace(path) >= 0;
    opts.eject_glyph = app::EjectGlyph();
    auto items = app::BuildSidebarDriveMenu(opts);
    if (!drive_locked) AppendQuickAccessCommand(s, items, {path});
    app::ApplyBuiltinMenuPrefs(items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Item);
    s.context_menu.OpenMenu(items);
    auto display = ExplorerMenu(s, s.context_menu.base_items());
    BeginCtxTiming(s, display.size(), seeded);
    InstallCtxPinHandlers(s);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(display));
    s.context_menu.RecordUsage(cmd);
    s.context_menu.CloseMenu();
    LogCtxTiming(s, cmd);
    if (HandleShellMenuCommand(s, cmd)) return;
    if (!drive_locked && HandleQuickAccessCommand(s, cmd, {path})) return;
    // Sidebar commands belong to the clicked drive, never the active selection.
    switch (cmd) {
    case app::CmdOpen:
        if (drive_locked) app::StartBitLockerUnlock(s.hwnd, ServiceWindow(s), WM_BITLOCKER_UNLOCK, root);
        else NavigateTo(s, path);
        break;
    case app::CmdOpenInNewTab:
        if (!drive_locked) OpenFolderTab(s, path);
        break;
    case app::CmdUnlockDrive:
        if (drive_locked) app::StartBitLockerUnlock(s.hwnd, ServiceWindow(s), WM_BITLOCKER_UNLOCK, root);
        break;
    case app::CmdEjectDrive:
        if (ejectable) StartPreparedDriveEject(s, root, drive_type);
        break;
    case app::CmdDisconnectDrive:
        if (remote) app::StartDriveDisconnect(s.hwnd, WM_DRIVE_VERB, root, false);
        break;
    case app::CmdCopyPath:
        ops::WriteClipboardText(shell_path);
        break;
    case app::CmdOpenTerminal:
        if (!drive_locked) s.ops.OpenTerminal(shell_path);
        break;
    case app::CmdProperties:
        s.ops.ShowProperties(shell_path);
        break;
    case app::CmdPinWorkspace:
        if (!drive_locked) {
            if (s.places.FindWorkspace(path) >= 0) s.places.UnpinWorkspace(path);
            else s.places.PinWorkspace(path, L"", 0, {path});
            InvalidateRect(s.hwnd, nullptr, FALSE);
        }
        break;
    case app::CmdSettingsContextMenu:
        OpenSettingsTab(s, 2);
        break;
    default: break;
    }
}

void ShowItemContextMenu(AppState& s, POINT screen_pt, std::optional<RECT> chip_anchor) {
    if (DeferContentSelection(s, [=](AppState& v) { ShowItemContextMenu(v, screen_pt, chip_anchor); })) return;
    if (!EnsureMenu(s)) return;
    app::Tab* tab = ActiveTab(s);
    if (tab && app::RecycleSelectionOf(*tab) == app::RecycleSelection::Mixed) return;
    const bool recycle_selection = IsRecycleTab(tab) || (tab && app::RecycleSelectionOf(*tab) == app::RecycleSelection::All);
    const std::vector<std::wstring> paths =
        tab ? SelectedFullPaths(*tab) : std::vector<std::wstring>{};
    std::vector<std::wstring> device_ids;
    std::wstring device_ext;
    std::wstring pc_device = tab ? PcDeviceShellId(*tab, tab->SelectedIndices()) : std::wstring{};
    if (tab && DeviceCtxTarget(*tab, tab->SelectedIndices(), device_ids, device_ext)) {
        if (!device_ids.empty()) StartCtxQuery(s, device_ids, false, device_ext);
        else s.context_menu.Close();
    } else if (!pc_device.empty()) {
        StartCtxQuery(s, {std::move(pc_device)}, false, std::wstring(kDeviceVerbKeyPrefix) + L"pc");
    } else if (tab && !paths.empty() && !recycle_selection) {
        StartCtxQuery(s, paths, false, StaticVerbKey(*tab, tab->SelectedIndices()));
    }
    s.context_menu.SeedComItemsFromCache();
    const bool seeded = s.context_menu.com_predicted();

    std::wstring undoLabel = s.ops.UndoLabel();
    const auto quick_paths = QuickAccessTargets(tab, false);
    auto base_items = BuildFinderItemMenu(s, s.ops.CanUndo(), undoLabel);
    std::vector<std::wstring> window_folders;
    if (!recycle_selection) {
        // 复制到 / 移动到: this window's other panes, then the other windows.
        size_t pane_folders = 0;
        if (!paths.empty()) {
            window_folders = PaneTransferFolders(s);
            pane_folders = window_folders.size();
            for (auto& folder : WindowTransferFolders(s)) {
                const auto same = [&](const std::wstring& path) { return _wcsicmp(path.c_str(), folder.c_str()) == 0; };
                if (window_folders.size() < app::kMaxWindowTransferTargets &&
                    std::none_of(window_folders.begin(), window_folders.end(), same))
                    window_folders.push_back(std::move(folder));
            }
        }
        const app::SelectionCaps caps = SelectionCapsOf(s);
        // Phone items go to another window's folder through Explorer's
        // engine (SubmitDeviceTransfer), like local ones.
        app::AppendWindowTransferCommands(base_items, window_folders, tab && (caps.copy || caps.cut),
                                          pane_folders, true);
        app::ApplyBuiltinMenuPrefs(base_items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Item);
    } else {
        app::ApplyBuiltinMenuPrefs(base_items, s.ctxMenuPrefs);
    }
    const bool waiting_for_seven_zip = AppendNativeCommandRows(s, base_items);
    s.context_menu.OpenMenu(base_items);
    if (waiting_for_seven_zip && !recycle_selection && !paths.empty()) {
        s.context_menu.DeferBaseItems([&s, paths] {
            const auto* current = ActiveTab(s);
            if (!current || SelectedFullPaths(*current) != paths)
                return std::vector<ui::FluentMenuItem>{};
            return extensions::native::ContextMenuCommandRows(s, nullptr, "pulse.7zip");
        });
        SetTimer(s.hwnd, kColdSevenZipMenuTimer, 50, PollColdSevenZipMenu);
    }
    auto display = recycle_selection ? std::move(base_items)
                                     : ExplorerMenu(s, s.context_menu.base_items());
    if (chip_anchor && !recycle_selection) {
        // Chip ⋯: 用 <pinned app> 打开 and
        // 固定到工具栏 ▸ lead the item menu.
        auto apps = ToolbarAppMenuItems(s);
        if (!apps.empty()) {
            apps.back().separator_after = true;
            display.insert(display.begin(), std::make_move_iterator(apps.begin()),
                           std::make_move_iterator(apps.end()));
        }
        // 自定义选中区… closes the chip's More menu.
        if (!display.empty()) display.back().separator_after = true;
        ui::FluentMenuItem customize;
        customize.command = app::kCmdSelChipCustomize;
        customize.text = l10n::Get(l10n::StringId::SelChipCustomize);
        customize.glyph = L"\xE713";
        display.push_back(std::move(customize));
    }

    if (!recycle_selection) BeginCtxTiming(s, display.size(), seeded);
    if (!recycle_selection) InstallCtxPinHandlers(s);
    // The chip opens on press; its release must stay outside the active menu rows.
    if (chip_anchor) s.menu->SetDropdownRect(*chip_anchor);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(display));
    if (waiting_for_seven_zip) KillTimer(s.hwnd, kColdSevenZipMenuTimer);
    const int favorite_index = cmd >= app::CmdTagBase && cmd < app::CmdTagBase + app::kMaxFavoriteTags
        ? s.places.FavoriteTagIndex(cmd - app::CmdTagBase + 1) : -1;
    s.context_menu.RecordUsage(cmd);
    s.context_menu.CloseMenu();
    LogCtxTiming(s, cmd);
    if (chip_anchor && cmd == app::kCmdSelChipCustomize) { ShowToolbarCustomize(s, 1); return; }
    if (chip_anchor && RunToolbarAppMenuCommand(s, cmd)) return;
    if (HandleShellMenuCommand(s, cmd)) return;
    if (HandleQuickAccessCommand(s, cmd, quick_paths)) return;
    const auto window_folder = [&](int base) {
        const int index = cmd - base;
        return index >= 0 && index < static_cast<int>(window_folders.size()) ? &window_folders[static_cast<size_t>(index)]
                                                                              : nullptr;
    };
    if (const std::wstring* folder = window_folder(app::CmdCopyToWindowBase)) TransferSelectionToFolder(s, *folder, false);
    else if (const std::wstring* moved_to = window_folder(app::CmdMoveToWindowBase)) TransferSelectionToFolder(s, *moved_to, true);
    else if (cmd == app::CmdTags) ShowTagPicker(s, screen_pt);
    else if (favorite_index >= 0)
        ToggleTagForSelection(s, s.places.tags[static_cast<size_t>(favorite_index)].id, paths);
    else if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}

namespace {
// The 新建 entries, shared with the toolbar New menu (defined below).
using NewTemplateCache = app::NewMenuCache<app::sysctx::NewTemplate>;
using NewTemplateSnapshot = NewTemplateCache::Snapshot;
NewTemplateSnapshot NewTemplatesForMenu(AppState& s);
void AppendNewTemplateState(std::vector<ui::FluentMenuItem>& items, const NewTemplateSnapshot& snapshot);
int TrackBackgroundNewMenu(AppState& s, POINT screen_pt, std::vector<ui::FluentMenuItem> display,
                           NewTemplateSnapshot& snapshot);
bool RunShellNewCommand(AppState& s, int cmd, const std::vector<app::sysctx::NewTemplate>& templates);
void AppendBackgroundNewMenu(std::vector<ui::FluentMenuItem>& items,
                             const std::vector<app::sysctx::NewTemplate>& templates);
void AppendFolderTools(AppState& s, std::vector<ui::FluentMenuItem>& items);
} // namespace

void ShowBackgroundContextMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::wstring kind;
    app::ParsePulsePath(tab->current_path, &kind, nullptr);
    app::BackgroundViewOptions view_options;
    view_options.view_mode = tab->view_mode;
    view_options.wall = tab->wall;
    view_options.auto_wall = s.appPrefs.photo_wall_auto;
    view_options.sort_column = tab->sort_column;
    view_options.sort_direction = tab->sort_direction;
    view_options.folder_sort = static_cast<int>(tab->EffectiveFolderSort());
    view_options.details_panel = s.showDetailsPanel;
    view_options.can_sort = kind != L"recent";
    view_options.indexed_search = (kind == L"search" || kind == L"saved-search") && !tab->content_results;
    view_options.show_path = kind == L"search" || kind == L"saved-search" || kind == L"recycle";
    view_options.filesystem = !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path);
    view_options.group_virtual = kind == L"search" || kind == L"saved-search" || app::IsTagViewKind(kind) || kind == L"recycle";
    view_options.can_group = !tab->content_results &&
        (view_options.filesystem || kind == L"recent" || view_options.group_virtual);
    view_options.group_by = tab->group_by;
    view_options.can_apply_group_all = view_options.can_group && view_options.filesystem;
    if (IsRecycleTab(tab)) {
        const bool can_empty = tab->snapshot && tab->EntryCount() != 0;
        const std::wstring undoLabel = s.ops.UndoLabel();
        auto items = app::BuildRecycleBackgroundMenu(s.ops.CanUndo(), undoLabel, can_empty);
        app::AppendBackgroundViewCommands(items, view_options);
        app::ApplyBuiltinMenuPrefs(items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Background);
        AppendNativeCommandRows(s, items);
        s.context_menu.OpenMenu(std::move(items));
        const int cmd = s.menu->TrackPopup(screen_pt, s.context_menu.base_items());
        s.context_menu.CloseMenu();
        if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
        return;
    }
    const std::wstring device_folder_id =
        IsDeviceTab(tab) ? app::DeviceRegistry::Instance().FolderShellId(tab->current_path) : std::wstring();
    if (!device_folder_id.empty()) {
        // A phone folder's background menu is the shell's own.
        StartCtxQuery(s, { device_folder_id }, true, std::wstring(kDeviceVerbKeyPrefix) + ipc::kBackgroundVerbKey);
        s.context_menu.SeedComItemsFromCache();
    } else if (tab && !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path)) {
        StartCtxQuery(s, { tab->current_path }, true, ipc::kBackgroundVerbKey);
        s.context_menu.SeedComItemsFromCache();
    } else {
        // This PC and Pulse views have no shell folder to ask: drop the last
        // item's Explorer rows (格式化 under This PC's background otherwise).
        s.context_menu.Close();
    }
    const bool seeded = s.context_menu.com_predicted();

    std::wstring undoLabel = s.ops.UndoLabel();
    bool canPaste = !s.tray.batches().empty() || ClipboardHasFiles();
    const auto recent_changes_path = app::RecentChangesMenuPath(*tab, true);
    const bool native_explorer = NativeExplorerRequestForTab(tab, app::CmdOpenNativeExplorerHere).has_value();
    auto base_items = app::BuildBackgroundMenu(canPaste, s.ops.CanUndo(), undoLabel, native_explorer);
    // 在另一栏打开: the folder shown, before 在资源管理器中打开 / 在终端中打开.
    if (!tab->current_path.empty() && OtherPaneForOpen(s)) {
        ui::FluentMenuItem other;
        other.command = app::CmdOpenInOtherPaneHere;
        other.text = l10n::Get(l10n::StringId::OpenInOtherPane);
        other.glyph = ui::command_icons::kGlyphMoveToPane;
        auto at = std::find_if(base_items.begin(), base_items.end(), [](const ui::FluentMenuItem& item) {
            return item.command == app::CmdOpenNativeExplorerHere || item.command == app::CmdOpenTerminal;
        });
        base_items.insert(at, std::move(other));
    }
    app::AppendRecentChangesCommand(base_items, recent_changes_path);
    app::AppendBackgroundViewCommands(base_items, view_options);
    ApplyWorkspacePinLabel(base_items, s);
    if (!CanPinNetwork(s)) EraseCommand(base_items, app::CmdPinNetwork);
    // This PC has no path of its own to copy (Explorer offers none there).
    if (tab->current_path.empty()) EraseCommand(base_items, app::CmdCopyPath);
    const auto quick_paths = QuickAccessTargets(tab, true);
    AppendQuickAccessCommand(s, base_items, quick_paths);
    const bool can_create_here = CanCreateHere(tab);
    auto new_templates = can_create_here ? NewTemplatesForMenu(s) : NewTemplateSnapshot{};
    if (can_create_here) {
        AppendBackgroundNewMenu(base_items, new_templates.list);
        for (auto& row : base_items) {
            if (row.command == app::CmdNone && row.text == l10n::Get(l10n::StringId::New))
                AppendNewTemplateState(row.children, new_templates);
        }
    }
    if (!tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path) && !app::IsUncServerRoot(tab->current_path))
        AppendFolderTools(s, base_items);
    // This PC, a server's share list, the Network view and other Pulse views
    // take no new items or pastes, and have no folder of their own to open a
    // terminal in or pin as a workspace.
    if (!can_create_here) {
        // A writable phone folder takes new folders (not empty files).
        const bool phone_folder = IsDeviceTab(tab) && app::DeviceRegistry::Instance().FolderWritable(tab->current_path);
        EraseCommand(base_items, app::CmdNewTextFile);
        if (!phone_folder) EraseCommand(base_items, app::CmdNewFolder);
        if (!CanPasteHere(tab)) EraseCommand(base_items, app::CmdPaste);  // a phone folder takes pastes
    }
    if (!view_options.filesystem || app::IsUncServerRoot(tab->current_path)) {
        for (int command : {app::CmdOpenTerminal, app::CmdPinWorkspace}) EraseCommand(base_items, command);
    }
    if (tab->current_path.empty()) {  // This PC, as in Explorer
        auto map = VerbRow(app::CmdMapNetworkDrive, l10n::Get(l10n::StringId::MapNetworkDrive).c_str(), L"\xE8CE");
        map.separator_after = true;
        base_items.insert(base_items.begin(), std::move(map));
    } else if (IsConnectServerPage(tab->current_path)) {  // the network page, a server's shares
        auto connect = VerbRow(app::CmdConnectServer, l10n::Get(l10n::StringId::ConnectServerMenu).c_str(), L"\xE968");
        auto map = VerbRow(app::CmdMapNetworkDrive, l10n::Get(l10n::StringId::MapNetworkDrive).c_str(), L"\xE8CE");
        map.separator_after = true;
        base_items.insert(base_items.begin(), std::move(map));
        base_items.insert(base_items.begin(), std::move(connect));
    }
    // In-app Git: pull / push / refresh for a folder inside a repository.
    const std::wstring git_root = tab->git_root;
    if (view_options.filesystem) AppendGitMenu(s, *tab, base_items);
    app::ApplyBuiltinMenuPrefs(base_items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Background);
    AppendNativeCommandRows(s, base_items);
    s.context_menu.OpenMenu(std::move(base_items));
    auto display = ExplorerMenu(s, s.context_menu.base_items());

    BeginCtxTiming(s, display.size(), seeded);
    InstallCtxPinHandlers(s);
    const int cmd = can_create_here
        ? TrackBackgroundNewMenu(s, screen_pt, std::move(display), new_templates)
        : s.menu->TrackPopup(screen_pt, std::move(display));
    s.context_menu.RecordUsage(cmd);
    s.context_menu.CloseMenu();
    LogCtxTiming(s, cmd);
    if (HandleShellMenuCommand(s, cmd)) return;
    if (HandleQuickAccessCommand(s, cmd, quick_paths)) return;
    if (RunShellNewCommand(s, cmd, new_templates.list)) return;
    if (cmd == app::CmdViewRecentChanges) { OpenChangeView(s, recent_changes_path); return; }
    if (cmd == app::CmdMapNetworkDrive) { RunMapNetworkDrive(s, L""); return; }
    if (HandleGitCommand(s, cmd, git_root)) return;
    if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}

namespace {
struct ToolbarToolDef {
    int command;   // toggles: none, they run as CmdToolbarToolBase + index
    const wchar_t* glyph;
    l10n::StringId label;
    const wchar_t* shortcut;
    bool toggle;
};
// The tools AppPrefs::toolbar_tools can pin, in app::kToolbarToolIds order
// (新建文件夹 is the New button itself and always shown). Toggles flip an
// existing setting; the toolbar shows them in the accent color while on.
constexpr ToolbarToolDef kToolbarTools[] = {
    {app::CmdNewTextFile, L"\xE8A5", l10n::StringId::NewTextDocument, L"", false},
    {app::CmdCopyPath, ui::command_icons::kGlyphCopyPath, l10n::StringId::CopyPath, L"Ctrl+Shift+C", false},
    {app::CmdOpenTerminal, L"\xE756", l10n::StringId::OpenInTerminal, L"", false},
    {app::CmdProperties, L"\xE946", l10n::StringId::Properties, L"Alt+Enter", false},
    {app::CmdUndo, L"\xE7A7", l10n::StringId::Undo, L"Ctrl+Z", false},
    {0, L"\xE7B3", l10n::StringId::SettingsShowHidden, L"", true},
    {0, L"\xEA18", l10n::StringId::SettingsShowProtected, L"", true},
    {0, L"\xE73F", l10n::StringId::SettingsDensityCompact, L"", true},
    {0, L"\xE8BF", l10n::StringId::ListZebraRows, L"", true},
    {0, L"\xE9D2", l10n::StringId::ListSizeBar, L"", true},
    {0, L"\xEC92", l10n::StringId::ListSmartDate, L"", true},
    {0, L"\xE739", l10n::StringId::ListSelectionOutline, L"", true},
    {0, L"\xE90C", l10n::StringId::HelpSidebar, L"Ctrl+B", true},
    {0, L"\xE793", l10n::StringId::TooltipToggleTheme, L"", true},
    // T3d: the former fixed buttons, then the rest of the prototype's tools.
    {app::CmdCut, L"\xE8C6", l10n::StringId::Cut, L"Ctrl+X", false},
    {app::CmdCopy, L"\xE8C8", l10n::StringId::Copy, L"Ctrl+C", false},
    {app::CmdPaste, L"\xE77F", l10n::StringId::Paste, L"Ctrl+V", false},
    {app::CmdRename, L"\xE8AC", l10n::StringId::Rename, L"F2", false},
    {app::CmdDelete, L"\xE74D", l10n::StringId::Delete, L"Delete", false},
    {0, ui::kToolbarSplitGlyph, l10n::StringId::SplitLayout, L"", false},       // opens the split menu
    {app::CmdDetailsPanel, L"\xE8A0", l10n::StringId::DetailsPane, L"", true},
    {app::CmdColumnLayout, ui::kToolbarColumnsGlyph, l10n::StringId::ColumnLayout, L"", true},
    {app::CmdSelectAll, L"\xE8B3", l10n::StringId::SelectAll, L"Ctrl+A", false},
    {app::CmdInvertSelection, L"\xE8AB", l10n::StringId::InvertSelection, L"", false},
    {app::CmdSelectWildcard, ui::command_icons::kGlyphSelectWild, l10n::StringId::HelpSelectPattern, L"", false},
    {app::CmdNewMarkdownFile, L"\xE943", l10n::StringId::MarkdownDocument, L"", false},
    {app::CmdViewRecentChanges, L"\xE81C", l10n::StringId::ToolbarSelRecent, L"", false},
    {app::CmdApplyViewToAllFolders, ui::command_icons::kGlyphApplyAll, l10n::StringId::ToolbarToolApplyAll, L"", false},
    {app::CmdSearchAll, L"\xE774", l10n::StringId::ToolbarToolSearchAll, L"", false},
    {app::CmdAdvancedSearch, ui::command_icons::kGlyphAdvSearch, l10n::StringId::AdvancedSearch, L"", false},
    {app::CmdOpenRecycle, L"\xE75C", l10n::StringId::RecycleBin, L"", false},
    {app::CmdMapNetworkDrive, L"\xE8CE", l10n::StringId::MapNetworkDrive, L"", false},
    {app::CmdShortcutHelp, L"\xE765", l10n::StringId::KeyboardShortcuts, L"", false},
    {app::CmdSettings, L"\xE713", l10n::StringId::Settings, L"", false},
    {app::CmdCompressZip, L"\xF012", l10n::StringId::ToolbarToolZip, L"", false},
    {app::CmdToggleFolderSizes, L"\xEDA2", l10n::StringId::ToolbarToolFolderSizes, L"", true},
    {0, L"\xE7C3", l10n::StringId::ToolbarToolExtensions, L"", true},
    {app::CmdGroupIntoFolder, ui::command_icons::kGlyphGroupFolder, l10n::StringId::NewFolderWithSelection_2, L"Ctrl+G", false},
    {app::CmdDissolveFolder, L"\xED25", l10n::StringId::UngroupFolder_2, L"Ctrl+Shift+G", false},
};
static_assert(std::size(kToolbarTools) == app::kToolbarToolCount, "one catalog row per toolbar_tools.h id");

// The selection chip's actions AppPrefs::toolbar_selection can keep, in
// app::kSelectionActionIds order. `hint` names the condition under which the
// item menu offers the row; `tool` is the same command on the tools page.
enum SelectionHint { kSelHintNone, kSelHintMulti, kSelHintTwoFolders, kSelHintFolders, kSelHintSearch };
struct SelectionActionDef {
    int command;
    int alt_command;
    const wchar_t* glyph;
    l10n::StringId label;
    SelectionHint hint;
    const wchar_t* tool;
};
constexpr SelectionActionDef kSelectionActions[] = {
    {app::CmdBatchRename, 0, ui::command_icons::kGlyphBatchRename, l10n::StringId::BatchRename, kSelHintMulti, nullptr},
    {app::CmdGroupIntoFolder, 0, ui::command_icons::kGlyphGroupFolder, l10n::StringId::NewFolderWithSelection_2, kSelHintMulti, L"group_folder"},
    {app::CmdDissolveFolder, 0, L"\xED25", l10n::StringId::UngroupFolder_2, kSelHintFolders, L"dissolve_folder"},
    {app::CmdCompareSideBySide, 0, ui::command_icons::kGlyphCompare, l10n::StringId::CompareSideBySide, kSelHintTwoFolders, nullptr},
    {app::CmdTags, 0, L"\xE8EC", l10n::StringId::TagsEllipsis, kSelHintNone, nullptr},
    {app::CmdCopyPath, 0, ui::command_icons::kGlyphCopyPath, l10n::StringId::CopyPath, kSelHintNone, L"copy_path"},
    {app::CmdOpenInNewTab, 0, L"\xE8A7", l10n::StringId::OpenNewTab, kSelHintFolders, nullptr},
    {app::CmdOpenPath, 0, ui::command_icons::kGlyphOpenPath, l10n::StringId::OpenPath, kSelHintSearch, nullptr},
    {app::CmdPinQuickAccess, app::CmdUnpinQuickAccess, ui::command_icons::kGlyphPinQuickAccess, l10n::StringId::SidebarQuickAccess, kSelHintNone, nullptr},
    {app::CmdProperties, 0, L"\xE946", l10n::StringId::Properties, kSelHintNone, L"properties"},
    {app::CmdOpenTerminal, 0, L"\xE756", l10n::StringId::OpenInTerminal, kSelHintNone, L"terminal"},
    {app::CmdViewRecentChanges, 0, L"\xE81C", l10n::StringId::ToolbarSelRecent, kSelHintNone, L"recent"},
    {app::CmdPinWorkspace, 0, ui::command_icons::kGlyphPinWorkspace, l10n::StringId::PinWorkspace, kSelHintNone, nullptr},
    {app::CmdPinNetwork, 0, ui::command_icons::kGlyphPinNetwork, l10n::StringId::PinNetwork, kSelHintNone, nullptr},
    {app::kCmdSelChipPinTo, 0, L"\xE718", l10n::StringId::SelChipPinTo, kSelHintNone, nullptr},
};
static_assert(std::size(kSelectionActions) == app::kSelectionActionCount, "one catalog row per toolbar_selection.h id");

// One shape per command (toolbar redesign §7): two different commands on the
// tools page or the selection chip never draw the same glyph.
constexpr bool SameGlyph(const wchar_t* a, const wchar_t* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
constexpr bool ToolbarGlyphsDistinct() {
    for (size_t i = 0; i < std::size(kToolbarTools); ++i)
        for (size_t j = i + 1; j < std::size(kToolbarTools); ++j)
            if (SameGlyph(kToolbarTools[i].glyph, kToolbarTools[j].glyph)) return false;
    for (size_t i = 0; i < std::size(kSelectionActions); ++i) {
        for (size_t j = i + 1; j < std::size(kSelectionActions); ++j)
            if (SameGlyph(kSelectionActions[i].glyph, kSelectionActions[j].glyph)) return false;
        for (const ToolbarToolDef& tool : kToolbarTools)
            if (tool.command != kSelectionActions[i].command && SameGlyph(tool.glyph, kSelectionActions[i].glyph))
                return false;
    }
    return true;
}
static_assert(ToolbarGlyphsDistinct(), "every toolbar command has its own glyph");
// Offered because of the moment rather than chosen by the user (toolbar
// redesign §5): drive / network / Recycle Bin verbs, split, two folders,
// several items, search results.
bool SituationalSelectionCommand(int command) {
    switch (command) {
    case app::CmdUnlockDrive: case app::CmdEjectDrive: case app::CmdDisconnectDrive: case app::CmdRestoreRecycle:
    case app::CmdMapNetworkDrive: case app::CmdUnpinNetwork: case app::CmdCopyToTarget: case app::CmdMoveToTarget:
    case app::CmdCompareSideBySide: case app::CmdBatchRename: case app::CmdOpenPath: case app::CmdForgetNetworkRecent:
    case app::CmdGroupIntoFolder: case app::CmdDissolveFolder: case app::CmdRenameNetwork:
        return true;
    default:
        return false;
    }
}
int SelectionActionFor(int command) {
    for (size_t i = 0; i < std::size(kSelectionActions); ++i)
        if (kSelectionActions[i].command == command || (kSelectionActions[i].alt_command && kSelectionActions[i].alt_command == command))
            return static_cast<int>(i);
    return -1;
}
// Menu labels end in "..." where a dialog follows; tiles and chips drop it.
std::wstring WithoutEllipsis(std::wstring label) {
    for (const wchar_t* tail : {L"...", L"\u2026"}) {
        const std::wstring_view t{tail};
        if (label.size() > t.size() && std::wstring_view{label}.ends_with(t)) label.resize(label.size() - t.size());
    }
    return label;
}
// Tools with a command of their own run it (details / columns too, which are
// toggles); the others (the setting switches, split) run as
// CmdToolbarToolBase + index, within its own reserved range.
static_assert(app::CmdToolbarToolBase + app::kToolbarToolCount <= app::CmdToolbarToolEnd);
int ToolbarToolCommand(size_t index) {
    return kToolbarTools[index].command ? kToolbarTools[index].command
                                        : app::CmdToolbarToolBase + static_cast<int>(index);
}
bool ToolbarToolPinned(const AppState& s, std::wstring_view id) {
    for (const auto& kept : s.appPrefs.toolbar_tools) if (kept == id) return true;
    return false;
}
// A toggle tool's setting, as the toolbar shows it.
bool ToolbarToggleOn(const AppState& s, size_t index) {
    const std::wstring_view id = app::kToolbarToolIds[index];
    const app::AppPrefs& p = s.appPrefs;
    if (id == L"hidden") return p.show_hidden_files;
    if (id == L"extensions") return p.show_file_extensions;
    if (id == L"protected") return p.show_protected_os_files;
    if (id == L"compact") return p.row_height <= 28;
    if (id == L"zebra") return p.list_zebra_rows;
    if (id == L"size_bar") return p.list_size_bar;
    if (id == L"smart_date") return p.list_smart_date;
    if (id == L"outline") return p.list_selection_outline;
    if (id == L"sidebar") return !p.sidebar_collapsed;  // lit = sidebar shown
    if (id == L"theme") return s.darkMode;
    if (id == L"details") return s.showDetailsPanel;
    if (id == L"folder_size") return p.folder_size_auto;
    if (id == L"columns") { const app::Tab* tab = s.pane ? s.pane->ActiveTab() : nullptr; return tab && tab->column_layout; }
    return false;
}
// More lists at most this many unpinned commands; 自定义工具栏 has them all.
constexpr size_t kMoreUnpinnedMax = 8;
// Commands taken off the toolbar this session lead that list, so a removed
// pin stays runnable and can be dragged back from More.
std::vector<std::wstring>& RecentlyUnpinned(const AppState& s) {
    static std::unordered_map<const AppState*, std::vector<std::wstring>> recent;
    return recent[&s];
}
void NoteUnpinned(const AppState& s, const std::vector<std::wstring>& before, const std::vector<std::wstring>& after) {
    auto& recent = RecentlyUnpinned(s);
    for (const auto& id : app::ToolbarToolsOnly(before)) {
        if (std::find(after.begin(), after.end(), id) != after.end()) continue;
        std::erase(recent, id);
        recent.insert(recent.begin(), id);
    }
    if (recent.size() > kMoreUnpinnedMax) recent.resize(kMoreUnpinnedMax);
}
ui::FluentMenuItem CustomizeToolbarItem() {
    ui::FluentMenuItem item;
    item.command = app::CmdCustomizeToolbar;
    item.text = l10n::Get(l10n::StringId::CustomizeToolbarMenu);
    item.glyph = L"\xE9E9";   // Sliders: arrange the toolbar (not the pin of 固定)
    return item;
}
} // namespace

namespace {
// The UI reads snapshots only. Registry enumeration and icon preparation remain
// on the IO worker; a rejected task or exception releases the single-flight slot.
NewTemplateCache& NewTemplates() {
    static NewTemplateCache cache;
    return cache;
}

NewTemplateSnapshot NewTemplatesForMenu(AppState& s) {
    NewTemplateCache& cache = NewTemplates();
    if (cache.BeginRefresh()) {
        const bool queued = s.worker.EnqueueIo([] {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            try {
                app::sysctx::Roots roots;
                roots.check_owner = false;
                auto fresh = app::sysctx::ListNewTemplates(roots);
                for (const auto& t : fresh) app::FileTypeMenuIcon(t.ext);
                NewTemplates().Complete(std::move(fresh));
            } catch (...) {
                NewTemplates().Fail();
            }
            if (SUCCEEDED(com)) CoUninitialize();
        });
        if (!queued) cache.Fail();
    }
    return cache.Read();
}

void AppendNewTemplateState(std::vector<ui::FluentMenuItem>& items, const NewTemplateSnapshot& snapshot) {
    if (snapshot.state == app::NewMenuLoadState::Ready) return;
    ui::FluentMenuItem status;
    status.enabled = false;
    status.text = l10n::Get(snapshot.state == app::NewMenuLoadState::Loading
        ? l10n::StringId::NewMenuLoading : l10n::StringId::NewMenuLoadFailed);
    if (!items.empty()) items.back().separator_after = true;
    items.push_back(std::move(status));
}

// One 新建 entry, the way Explorer makes it.
void CreateFromNewTemplate(AppState& s, const app::sysctx::NewTemplate& t) {
    app::Tab* tab = ActiveTab(s);
    if (!CanCreateHere(tab)) return;
    const std::wstring dir = tab->current_path;
    const std::wstring stem = TagLabel(l10n::StringId::NewItemNamed, t.display);
    if (_wcsicmp(t.ext.c_str(), L".lnk") == 0) {
        s.ops.CreateShellNew(dir, l10n::Get(l10n::StringId::NewShortcutName), t.ext, {});
        return;
    }
    if (!t.command.empty() && t.template_file.empty() && t.data.empty() && !t.null_file) {
        // Command-only entries (联系人 …) create the file themselves.
        s.ops.CreateShellNew(dir, stem, t.ext, t.command);
        return;
    }
    CreateNewFileItem(s, stem, t.ext, t.template_file, t.data);
}

// Explorer's 新建 entries as menu rows: 快捷方式… joins Pulse's own rows, the
// file types (with the icons Explorer shows) follow after a separator.
void AppendShellNewRows(std::vector<ui::FluentMenuItem>& items,
                        const std::vector<app::sysctx::NewTemplate>& templates, bool can_create) {
    std::vector<ui::FluentMenuItem> system_rows;
    for (size_t i = 0; i < templates.size() && i < static_cast<size_t>(app::kMaxShellNewItems); ++i) {
        const auto& t = templates[i];
        // Pulse's own rows already cover these.
        if (_wcsicmp(t.ext.c_str(), L".txt") == 0 || _wcsicmp(t.ext.c_str(), L".md") == 0) continue;
        ui::FluentMenuItem row;
        row.command = app::CmdShellNewBase + static_cast<int>(i);
        row.enabled = can_create;
        if (_wcsicmp(t.ext.c_str(), L".lnk") == 0) {
            row.text = t.display + L"\u2026";
            row.glyph = L"\xE71B";
            items.push_back(std::move(row));
            continue;
        }
        row.text = t.display;
        row.icon = app::FileTypeMenuIcon(t.ext);
        row.glyph = L"\xE8A5";
        system_rows.push_back(std::move(row));
    }
    if (!system_rows.empty()) {
        if (!items.empty()) items.back().separator_after = true;
        for (auto& row : system_rows) items.push_back(std::move(row));
    }
}

bool RunShellNewCommand(AppState& s, int cmd, const std::vector<app::sysctx::NewTemplate>& templates) {
    if (cmd < app::CmdShellNewBase || cmd >= app::CmdShellNewBase + app::kMaxShellNewItems) return false;
    const size_t index = static_cast<size_t>(cmd - app::CmdShellNewBase);
    if (index < templates.size()) CreateFromNewTemplate(s, templates[index]);
    return true;
}

// 查找重复文件 and, if the assistant is enabled and connected, AI 整理此文件夹….
void AppendFolderTools(AppState& s, std::vector<ui::FluentMenuItem>& items) {
    size_t at = 0;
    const std::wstring new_text = l10n::Get(l10n::StringId::New);
    for (size_t i = 0; i < items.size(); ++i) {
        if (!items[i].children.empty() && items[i].text == new_text) { at = i + 1; break; }
        if (items[i].command == app::CmdNewFolder || items[i].command == app::CmdNewTextFile) at = i + 1;
    }
    std::vector<ui::FluentMenuItem> rows;
    rows.push_back(VerbRow(app::CmdFindDuplicates, l10n::Get(l10n::StringId::ActFindDuplicates), L"\xE8C8"));
    if (AiAssistantEnabled(s) && AiAgentConnected())
        rows.push_back(VerbRow(app::CmdAiOrganizeHere, l10n::Get(l10n::StringId::ActOrganizeHere),
                               ui::command_icons::kGlyphSparkle));
    if (at > 0) {
        rows.back().separator_after = items[at - 1].separator_after;
        items[at - 1].separator_after = false;
    } else {
        rows.back().separator_after = true;
    }
    items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), std::make_move_iterator(rows.begin()),
                 std::make_move_iterator(rows.end()));
}

void AppendBackgroundNewMenu(std::vector<ui::FluentMenuItem>& items,
                             const std::vector<app::sysctx::NewTemplate>& templates) {
    size_t at = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].command == app::CmdNewFolder) at = i + 1;
        if (items[i].command == app::CmdNewTextFile) at = i + 1;
    }
    ui::FluentMenuItem header;
    header.command = app::CmdNone;
    header.text = l10n::Get(l10n::StringId::New);
    header.glyph = L"\xE710";
    for (auto& row : app::BuildNewMenu()) {
        header.children.push_back(std::move(row));
    }
    AppendShellNewRows(header.children, templates, true);
    if (header.children.empty()) return;
    header.children.back().separator_after = false;
    if (at > 0) {
        header.separator_after = items[at - 1].separator_after;
        items[at - 1].separator_after = false;
    }
    items.insert(items.begin() + static_cast<std::ptrdiff_t>(at), std::move(header));
}

// A thread timer belongs to this modal invocation, never to AppState or the
// worker. Nested menus get distinct IDs; destruction cancels the callback.
class NewMenuRefreshTimer {
public:
    explicit NewMenuRefreshTimer(std::function<void()> poll) : poll_(std::move(poll)) {
        id_ = SetTimer(nullptr, 0, 100, Tick);
        if (id_) Timers().emplace(id_, this);
    }
    ~NewMenuRefreshTimer() {
        if (id_) {
            KillTimer(nullptr, id_);
            Timers().erase(id_);
        }
    }
    NewMenuRefreshTimer(const NewMenuRefreshTimer&) = delete;
    NewMenuRefreshTimer& operator=(const NewMenuRefreshTimer&) = delete;
private:
    static std::unordered_map<UINT_PTR, NewMenuRefreshTimer*>& Timers() {
        static thread_local std::unordered_map<UINT_PTR, NewMenuRefreshTimer*> timers;
        return timers;
    }
    static void CALLBACK Tick(HWND, UINT, UINT_PTR id, DWORD) {
        const auto found = Timers().find(id);
        if (found != Timers().end()) found->second->poll_();
    }
    UINT_PTR id_ = 0;
    std::function<void()> poll_;
};

int TrackBackgroundNewMenu(AppState& s, POINT screen_pt, std::vector<ui::FluentMenuItem> display,
                           NewTemplateSnapshot& snapshot) {
    bool settled = false;
    NewMenuRefreshTimer timer([&] {
        if (settled || !s.context_menu.menu_open() || !s.menu || !s.menu->IsOpen()) return;
        auto fresh = NewTemplates().Read();
        if (fresh.revision == snapshot.revision) return;
        auto children = app::BuildNewMenu();
        AppendShellNewRows(children, fresh.list, true);
        AppendNewTemplateState(children, fresh);
        app::ApplyBuiltinMenuPrefs(children, s.ctxMenuPrefs);
        if (!children.empty()) children.back().separator_after = false;
        // A visible flyout vetoes changes. Retry after the pointer leaves it;
        // neither the controller nor dispatch indices advance until accepted.
        if (s.context_menu.TryReplaceBaseFlyout(l10n::Get(l10n::StringId::New),
                std::move(children), s.ctxMenuPrefs, [&s](std::vector<ui::FluentMenuItem> rows) {
                    return s.menu->ReplaceItems(std::move(rows));
                })) {
            snapshot = std::move(fresh);
            settled = true;
        }
    });
    return s.menu->TrackPopup(screen_pt, std::move(display));
}

} // namespace

void ShowNewDropdown(AppState& s) {
    if (!EnsureMenu(s)) return;
    const auto anchor = s.renderer.NewCommandRect((float)s.compositor.Width()); POINT pt{(LONG)anchor.left, (LONG)anchor.bottom};
    ClientToScreen(s.hwnd, &pt);
    auto items = app::BuildNewMenu();
    // Prototype: Pulse's types, 快捷方式…, then what the system 新建 menu
    // offers (with the file type icons Explorer shows), then 自定义工具栏.
    // Never block the UI thread waiting for cold HKCR ShellNew enumeration.
    const auto template_snapshot = NewTemplatesForMenu(s);
    const auto& templates = template_snapshot.list;
    const app::Tab* active = ActiveTab(s);
    const bool can_create = CanCreateHere(active);
    // A writable phone folder takes new folders only, not files (CreateDeviceFolder).
    const bool phone_folder = !can_create && IsDeviceTab(active) &&
        app::DeviceRegistry::Instance().FolderWritable(active->current_path);
    for (auto& item : items) item.enabled = can_create || (phone_folder && item.command == app::CmdNewFolder);
    AppendShellNewRows(items, templates, can_create);
    if (can_create) AppendNewTemplateState(items, template_snapshot);
    items.back().separator_after = true;
    // 「新建」按钮的主操作 (was a section of the old customize sheet).
    ui::FluentMenuItem primary;
    primary.text = l10n::Get(l10n::StringId::NewButtonPrimary);
    primary.glyph = L"\xE710";
    const l10n::StringId choices[] = {l10n::StringId::NewPrimaryFolder, l10n::StringId::NewPrimaryLast,
                                      l10n::StringId::NewPrimaryMenu};
    for (int i = 0; i < 3; ++i) {
        ui::FluentMenuItem row;
        row.command = app::CmdNewPrimaryBase + i;
        row.text = l10n::Get(choices[i]);
        row.radio = s.appPrefs.toolbar_new_primary == i;
        row.radio_group = true;
        primary.children.push_back(std::move(row));
    }
    items.push_back(std::move(primary));
    items.push_back(CustomizeToolbarItem());
    {
        // Motion v2 "newmenu": the menu grows out of the 新建 button.
        POINT tl{(LONG)anchor.left, (LONG)anchor.top}, br{(LONG)anchor.right, (LONG)anchor.bottom};
        ClientToScreen(s.hwnd, &tl);
        ClientToScreen(s.hwnd, &br);
        s.menu->SetMorphFrom(RECT{tl.x, tl.y, br.x, br.y});
    }
    int cmd = s.menu->TrackPopup(pt, std::move(items));
    if (RunShellNewCommand(s, cmd, templates)) return;
    if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}

// ---------------------------------------------------------------------------
// Stage 1B-2: OLE drag & drop wiring.
void ShowSplitDropdown(AppState& s) {
    if (!EnsureMenu(s)) return;
    // Under the split pin when it is on the toolbar (T3d), else under More.
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                   s.pane ? s.pane->filter_expand : 0.0f);
    D2D1_RECT_F anchor = layout.overflow;
    size_t slot = 0;
    for (const auto& id : s.appPrefs.toolbar_tools) {
        if (!app::IsToolbarTool(id)) continue;
        if (id == L"split") {
            if (slot < layout.pins.size() && layout.pins[slot].right > layout.pins[slot].left) anchor = layout.pins[slot];
            break;
        }
        ++slot;
    }
    POINT pt{(LONG)anchor.left, (LONG)anchor.bottom};
    ClientToScreen(s.hwnd, &pt);
    auto items = app::BuildSplitMenu(static_cast<int>(LayoutOf(s)));
    if (!items.empty()) items.back().separator_after = true;
    const app::LayoutTab* lt = s.window_tabs.Active();
    ui::FluentMenuItem compare;
    compare.command = app::CmdCompareToggle;
    compare.text = l10n::Get(l10n::StringId::CompareMenu);
    compare.glyph = L"\xE89F";
    compare.checked = lt && lt->compare;
    compare.enabled = FolderCompareAvailable(s);
    items.push_back(std::move(compare));
    if (lt && lt->compare) {
        ui::FluentMenuItem diff;
        diff.command = app::CmdCompareDiffOnly;
        diff.text = l10n::Get(l10n::StringId::CompareDiffOnly);
        diff.glyph = L"\xE71C"; // filter
        diff.checked = lt->compare_diff_only;
        items.push_back(std::move(diff));
    }
    int cmd = s.menu->TrackPopup(pt, std::move(items));
    if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}

// ---------------------------------------------------------------------------
// Browser-style tab groups: named + colored; strip chips open the group popup.
// ---------------------------------------------------------------------------
void RefreshSidebarModel(AppState& s) {
    RequestSidebarRefresh(s, true);
    if (s.networkLocations) RequestNetworkLocations(s);
}

void ShowDeviceHelp(AppState& s) {
    ui::ConfirmDialogSpec spec;
    spec.tone = ui::ConfirmTone::Info;
    spec.glyph = L"\xE8EA";  // CellPhone
    spec.title = l10n::Get(l10n::StringId::DeviceHelpTitle).c_str();
    const l10n::StringId steps[] = {l10n::StringId::DeviceHelpStep1, l10n::StringId::DeviceHelpStep2,
                                    l10n::StringId::DeviceHelpStep3};
    // One wrapped paragraph per step: card rows are one line, these are sentences.
    for (int i = 0; i < 3; ++i) {
        if (i) spec.message += L"\n";
        spec.message += std::to_wstring(i + 1) + L". " + l10n::Get(steps[i]).c_str();
    }
    spec.note = l10n::Get(l10n::StringId::DeviceHelpNote).c_str();
    spec.confirm_text = l10n::Get(l10n::StringId::TeachGotIt).c_str();
    spec.single_button = true;
    (void)ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor);
}

app::SidebarEntry* QuickAccessEntryForPath(AppState& s,
                                                   const std::wstring& path) {
    for (auto* group : { &s.sidebar.quick_access, &s.sidebar.cloud, &s.sidebar.starred }) {
        for (auto& entry : *group) {
            if (entry.path.empty() || entry.path == app::MakeRecyclePath()) continue;
            if (_wcsicmp(entry.path.c_str(), path.c_str()) == 0)
                return &entry;
        }
    }
    return nullptr;
}

void ShowStarredBadgeEditor(AppState& s, const std::wstring& path,
                                    POINT screen_pt) {
    const app::StarredItem* initial = s.places.FindStarred(path);
    // Quick-access badges are stored in the places catalog: the sidebar model
    // is rebuilt on restart, language and volume changes (#41).
    const bool quick_access = !initial && QuickAccessEntryForPath(s, path);
    if ((!initial && !quick_access) || !EnsureMenu(s)) return;
    constexpr int kCustomColor = 30100;
    const app::QuickAccessBadge* saved = quick_access ? s.places.FindQuickAccessBadge(path) : nullptr;
    uint32_t color = initial ? initial->badge_rgb : saved ? saved->badge_rgb : app::kDefaultBadgeRgb;
    std::wstring current_text = initial ? initial->badge : saved ? saved->badge : std::wstring();
    s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::BadgeTextHint));
    s.menu->SetInitialFilterText(current_text);
    s.menu->SetFilterMinWidth(260.0f);
    auto build = [&](const std::wstring& query) {
        current_text = query.substr(0, 12);
        if (initial) s.places.SetStarredBadge(path, query, color);
        else s.places.SetQuickAccessBadge(path, query, color);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        std::vector<ui::FluentMenuItem> items;
        ui::FluentMenuItem strip;
        const auto& palette = TagColorPalette(s);
        for (int i = 0; i < static_cast<int>(palette.size()); ++i) {
            ui::FluentMenuSwatch sw;
            sw.command = app::CmdTabColorBase + i;
            sw.color = ui::HexColor(palette[static_cast<size_t>(i)]);
            sw.checked = color == palette[static_cast<size_t>(i)];
            strip.quick_swatches.push_back(sw);
        }
        items.push_back(std::move(strip));
        ui::FluentMenuItem custom;
        custom.command = kCustomColor;
        custom.text = l10n::Get(l10n::StringId::CustomColor);
        custom.has_swatch = true;
        custom.swatch_color = ui::HexColor(color);
        custom.separator_after = true;
        items.push_back(std::move(custom));
        return items;
    };
    auto apply_color = [&](uint32_t next) {
        color = next;
        if (initial) s.places.SetStarredBadge(path, current_text, color);
        else s.places.SetQuickAccessBadge(path, current_text, color);
    };
    for (;;) {
        const int cmd = s.menu->TrackPopup(screen_pt,
            build(initial ? initial->badge : current_text),
            [&](const std::wstring& query) { return build(query); });
        const auto& palette = TagColorPalette(s);
        if (cmd >= app::CmdTabColorBase &&
            cmd < app::CmdTabColorBase + static_cast<int>(palette.size())) {
            apply_color(palette[static_cast<size_t>(cmd - app::CmdTabColorBase)]);
            break;
        }
        if (cmd == kCustomColor) {
            uint32_t picked = color;
            if (ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(),
                                           s.scale, screen_pt, picked, s.darkMode, picked)) {
                apply_color(picked);
                AppendCustomTagColor(s, picked);
                continue;
            }
        }
        break;
    }
    s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::TabMenuSearch));
    RefreshStarredViews(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ShowCuratedItemMenu(AppState& s, const std::wstring& path,
                                bool recent, POINT screen_pt, int builtin) {
    if (path.empty() || !EnsureMenu(s)) return;
    constexpr int kCustomColor = 30100;
    // 收藏夹分组与分隔线: 放进分组 › (each group, 新建分组…, 移出分组) and the
    // separator after it.
    constexpr int kNewGroup = 30190, kLeaveGroup = 30191, kSeparator = 30192, kGroupBase = 30200;
    constexpr int kOpenNewTab = app::CmdOpenInNewTab;
    std::vector<std::wstring> group_ids;
    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem open;
    open.command = app::CmdOpen;
    open.text = l10n::Get(l10n::StringId::Open);
    open.glyph = L"\xE8A0";
    items.push_back(std::move(open));
    // #58-2: folder places (quick access, starred folders) also open in a new
    // tab; the shortcut column names the mouse gestures for it.
    if (const app::StarredItem* place = s.places.FindStarred(path);
        !recent && ((place && place->kind == app::PlaceItemKind::Folder) || QuickAccessEntryForPath(s, path))) {
        ui::FluentMenuItem new_tab;
        new_tab.command = kOpenNewTab;
        new_tab.text = l10n::Get(l10n::StringId::OpenNewTab);
        new_tab.shortcut = l10n::Get(l10n::StringId::QuickAccessNewTabHint);
        new_tab.glyph = L"\xE8A7";
        items.push_back(std::move(new_tab));
    }
    if (recent) {
        ui::FluentMenuItem remove;
        remove.command = app::CmdRemoveRecent;
        remove.text = l10n::Get(l10n::StringId::RemoveRecent);
        remove.glyph = L"\xE711";
        items.push_back(std::move(remove));
    } else {
        ui::FluentMenuItem badge;
        badge.command = app::CmdEditStarBadge;
        badge.text = l10n::Get(l10n::StringId::EditBadge);
        badge.glyph = L"\xE8D2";
        items.push_back(std::move(badge));
        const app::StarredItem* starred = s.places.FindStarred(path);
        const app::QuickAccessBadge* quick_badge = s.places.FindQuickAccessBadge(path);
        const uint32_t badge_rgb = starred ? starred->badge_rgb
            : quick_badge ? quick_badge->badge_rgb : app::kDefaultBadgeRgb;
        const auto& palette = TagColorPalette(s);
        ui::FluentMenuItem colors;
        colors.command = app::CmdNone;
        colors.quick_swatches.reserve(palette.size());
        for (size_t i = 0; i < palette.size(); ++i) {
            ui::FluentMenuSwatch swatch;
            swatch.command = app::CmdTabColorBase + static_cast<int>(i);
            swatch.color = ui::HexColor(palette[i]);
            swatch.checked = badge_rgb == palette[i];
            colors.quick_swatches.push_back(std::move(swatch));
        }
        colors.separator_after = true;
        items.push_back(std::move(colors));
        ui::FluentMenuItem custom;
        custom.command = kCustomColor;
        custom.text = l10n::Get(l10n::StringId::CustomColor);
        custom.has_swatch = true;
        custom.swatch_color = ui::HexColor(badge_rgb);
        custom.separator_after = true;
        items.push_back(std::move(custom));
        if (starred && starred->kind != app::PlaceItemKind::File) {
            ui::FluentMenuItem move;
            move.text = l10n::Get(l10n::StringId::FavoritesGroupMoveTo);
            move.glyph = L"\xE8F1";
            for (const auto& group : s.places.starred_groups) {
                if (group_ids.size() >= 90) break;
                // An emptied group lingers for the snack's undo; it is not offered.
                if (std::none_of(s.places.starred_items.begin(), s.places.starred_items.end(),
                                 [&](const app::StarredItem& item) { return item.group == group.id; }))
                    continue;
                ui::FluentMenuItem entry;
                entry.command = kGroupBase + static_cast<int>(group_ids.size());
                entry.text = group.name;
                entry.checked = starred->group == group.id;
                move.children.push_back(std::move(entry));
                group_ids.push_back(group.id);
            }
            if (!move.children.empty()) move.children.back().separator_after = true;
            ui::FluentMenuItem create;
            create.command = kNewGroup;
            create.text = l10n::Get(l10n::StringId::FavoritesGroupNew);
            create.glyph = L"\xE710";
            move.children.push_back(std::move(create));
            if (!starred->group.empty()) {
                ui::FluentMenuItem leave;
                leave.command = kLeaveGroup;
                leave.text = l10n::Get(l10n::StringId::FavoritesGroupLeave);
                move.children.push_back(std::move(leave));
            }
            items.push_back(std::move(move));
        }
        if (starred && starred->group.empty()) {
            // Inside a group a separator would not show; the group has its own.
            ui::FluentMenuItem line;
            line.command = kSeparator;
            line.text = l10n::Get(starred->separator_after ? l10n::StringId::FavoritesSeparatorRemove
                                                           : l10n::StringId::FavoritesSeparatorAdd);
            line.separator_after = true;
            items.push_back(std::move(line));
        }
        if (starred) {
            ui::FluentMenuItem remove;
            remove.command = app::CmdRemoveStarred;
            remove.text = l10n::Get(l10n::StringId::Unstar);
            remove.glyph = L"\xE735";
            items.push_back(std::move(remove));
        }
    }
    const auto* favorite = s.places.FindStarred(path);
    const auto* recent_item = s.places.FindRecent(path);
    const bool known_folder = (favorite && favorite->kind == app::PlaceItemKind::Folder) ||
        (recent_item && recent_item->kind == app::PlaceItemKind::Folder) ||
        (!fs::IsVirtualPath(path) && QuickAccessEntryForPath(s, path));
    if (!recent) AppendKnownFolderMenu(s, items, builtin);
    if (known_folder) AppendQuickAccessCommand(s, items, {path});
    app::ApplyBuiltinMenuPrefs(items, s.ctxMenuPrefs, app::BuiltinMenuSurface::Item);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(items));
    if (!recent && HandleKnownFolderMenuCommand(s, cmd, builtin, screen_pt)) return;
    if (HandleQuickAccessCommand(s, cmd, known_folder ? std::vector<std::wstring>{path}
                                                                   : std::vector<std::wstring>{})) return;
    if (cmd >= kGroupBase && cmd < kGroupBase + static_cast<int>(group_ids.size())) {
        s.places.SetStarredItemGroup(path, group_ids[static_cast<size_t>(cmd - kGroupBase)]);
        RefreshStarredViews(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    if (cmd == kNewGroup) {
        CreateStarredGroupAndEdit(s, path, screen_pt);
        return;
    }
    if (cmd == kLeaveGroup || cmd == kSeparator) {
        if (const app::StarredItem* item = s.places.FindStarred(path)) {
            if (cmd == kLeaveGroup) s.places.SetStarredItemGroup(path, std::wstring{}, false);
            else s.places.SetStarredSeparator(path, !item->separator_after);
        }
        RefreshStarredViews(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    if (cmd == kOpenNewTab) {
        if (!OpenSidebarKnownFolder(s, builtin, SidebarFolderOpenMode::NewTab)) OpenFolderTab(s, path);
        return;
    }
    if (cmd == app::CmdOpen) {
        if (OpenSidebarKnownFolder(s, builtin, SidebarFolderOpenMode::Current)) return;
        const DWORD attrs = GetFileAttributesW(path.c_str());
        const bool is_dir = attrs != INVALID_FILE_ATTRIBUTES &&
                            (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (is_dir) NavigateTo(s, path);
        else if (attrs != INVALID_FILE_ATTRIBUTES &&
                 (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
                 IsExtensionPackageFilePath(path) &&
                 OpenExtensionPackageInStore(s, path)) {
            RecordRecentOpen(s, path, app::PlaceItemKind::File);
        } else if (attrs != INVALID_FILE_ATTRIBUTES) {
            s.ops.OpenWith(path);
            RecordRecentOpen(s, path, app::PlaceItemKind::File);
        }
    } else if (cmd == app::CmdEditStarBadge) {
        ShowStarredBadgeEditor(s, path, screen_pt);
    } else if (cmd >= app::CmdTabColorBase &&
               cmd < app::CmdTabColorBase + static_cast<int>(TagColorPalette(s).size())) {
        const uint32_t color = TagColorPalette(s)[static_cast<size_t>(
            cmd - app::CmdTabColorBase)];
        if (auto* starred = s.places.FindStarred(path)) {
            s.places.SetStarredBadge(path, starred->badge, color);
            RefreshStarredViews(s);
        } else if (QuickAccessEntryForPath(s, path)) {
            const app::QuickAccessBadge* quick_badge = s.places.FindQuickAccessBadge(path);
            s.places.SetQuickAccessBadge(path, quick_badge ? quick_badge->badge : std::wstring(), color);
        }
    } else if (cmd == kCustomColor) {
        const app::StarredItem* starred = s.places.FindStarred(path);
        const app::QuickAccessBadge* quick_badge = s.places.FindQuickAccessBadge(path);
        const std::wstring quick_text = quick_badge ? quick_badge->badge : std::wstring();
        uint32_t picked = starred ? starred->badge_rgb
            : quick_badge ? quick_badge->badge_rgb : app::kDefaultBadgeRgb;
        if (ui::ColorPickerPopup::Pick(s.hwnd, &s.compositor, s.menu.get(),
                                       s.scale, screen_pt, picked, s.darkMode, picked)) {
            AppendCustomTagColor(s, picked);
            if (starred) {
                s.places.SetStarredBadge(path, starred->badge, picked);
                RefreshStarredViews(s);
            } else if (QuickAccessEntryForPath(s, path)) {
                s.places.SetQuickAccessBadge(path, quick_text, picked);
            }
        }
    }
    if (cmd == app::CmdRemoveStarred) {
        if (s.places.IsStarred(path)) ToggleStarred(s, path);
    } else if (cmd == app::CmdRemoveRecent) {
        if (s.places.RemoveRecent(path)) RefreshRecentViews(s);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

bool ApplyViewToAllFolders(AppState& s, bool confirm) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return false;
    if (confirm) {
        ui::ConfirmDialogSpec spec;
        spec.title = l10n::Get(l10n::StringId::ApplyViewAllTitle);
        spec.message = l10n::Get(l10n::StringId::ApplyViewAllMessage);
        spec.confirm_text = l10n::Get(l10n::StringId::ApplyViewAllConfirm);
        spec.cancel_text = l10n::Get(l10n::StringId::Cancel);
        if (!ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor)) return false;
        tab = ActiveTab(s);  // the modal dialog pumps messages
        if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return false;
    }
    // Grouping keeps its own per-folder memory (Downloads defaults to Date).
    const int folder_mode = static_cast<int>(tab->EffectiveFolderSort());
    s.appPrefs.folder_views.ApplyToAll(tab->view_mode);
    s.appPrefs.folder_sorts.ApplyToAll({ tab->sort_column, tab->sort_direction });
    const auto sort_column = tab->sort_column;
    const auto sort_direction = tab->sort_direction;
    s.appPrefs.folder_sort_mode = folder_mode;
    app::SetFolderSortMode(app::FolderSortModeFromInt(folder_mode));
    s.appPrefs.Save();
    // Clearing saved overrides is not enough: open tabs still carry their old
    // sort keys and cached order, including tabs in other windows.
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        std::vector<std::wstring> paths;
        ForEachPane(window, [&](app::Pane& pane) {
            auto* shown = pane.ActiveTab();
            if (!shown || shown->current_path.empty() || fs::IsVirtualPath(shown->current_path) ||
                shown->content_results || shown->search_content_active) return;
            shown->sort_column = sort_column;
            shown->sort_direction = sort_direction;
            shown->folder_sort = -1;
            shown->search_relevance = false;
            if (std::find(paths.begin(), paths.end(), shown->current_path) == paths.end())
                paths.push_back(shown->current_path);
        });
        for (const auto& path : paths) {
            window.store.MarkDirty(path);
            RefreshPath(window, path, RefreshReason::Explicit);
        }
        InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    return true;
}

bool ApplyGroupToAllFolders(AppState& s, int group_by, bool confirm) {
    auto usable = [&s] {
        const app::Tab* tab = ActiveTab(s);
        return tab && !tab->content_results && !tab->current_path.empty() &&
               !fs::IsVirtualPath(tab->current_path);
    };
    if (!usable()) return false;
    const app::GroupBy by = app::GroupByFromInt(group_by);
    if (by == app::GroupBy::Location) return false;  // multi-folder views only
    if (by > app::GroupBy::Location) return false;   // fixed views and media groups: never a default
    if (confirm) {
        ui::ConfirmDialogSpec spec;
        spec.title = l10n::Get(l10n::StringId::ApplyViewAllTitle);
        if (by == app::GroupBy::None) {
            spec.message = l10n::Get(l10n::StringId::ApplyGroupNoneMessage);
        } else {
            static constexpr l10n::StringId kLabels[] = {
                l10n::StringId::GroupNone, l10n::StringId::GroupByName, l10n::StringId::GroupByDate,
                l10n::StringId::GroupByType, l10n::StringId::GroupBySize, l10n::StringId::GroupByTag};
            wchar_t buf[512]{};
            swprintf_s(buf, l10n::Get(l10n::StringId::ApplyGroupAllMessageFormat).c_str(),
                       l10n::Get(kLabels[static_cast<int>(by)]).c_str());
            spec.message = buf;
        }
        spec.confirm_text = l10n::Get(l10n::StringId::ApplyViewAllConfirm);
        spec.cancel_text = l10n::Get(l10n::StringId::Cancel);
        if (!ui::ShowConfirmDialog(s.hwnd, spec, s.darkMode, s.accentColor)) return false;
        if (!usable()) return false;  // the modal dialog pumps messages
    }
    // Show it here first, then make it the default: ApplyToAll also drops the
    // per-folder entry SetGroupBy just wrote, so this folder follows later changes.
    SetGroupBy(s, static_cast<int>(by));
    s.appPrefs.folder_groups.ApplyToAll(by);
    s.appPrefs.Save();
    return true;
}

// Drop groups with no remaining members (after mass closes / leave operations).
namespace {
// One item keeps its place on screen across a view change: ref (client
// pixels) stays at the same fraction of the item's rect.
struct ZoomAnchor {
    int source = -1;
    bool pointer = false;
    float ref_x = 0.0f, ref_y = 0.0f;
    float frac_x = 0.5f, frac_y = 0.5f;
};

std::optional<ZoomAnchor> CaptureZoomAnchor(AppState& s, const app::Tab& tab, const POINT* point) {
    ui::PaneViewModel pane;
    MaxScrollForActivePane(s, &pane);
    const int count = static_cast<int>(pane.EntryCount());
    // Details tree rows index base entries first, so their sources match the
    // icon views; an expanded child (past the base) simply finds no row later.
    if (count == 0) return std::nullopt;
    const D2D1_RECT_F bounds = FocusedPaneRect(s);
    const D2D1_RECT_F list = s.renderer.PaneListRect(pane, bounds);
    auto on_screen = [&](const D2D1_RECT_F& r) {
        return r.bottom > list.top && r.top < list.bottom && r.right > list.left && r.left < list.right;
    };
    ZoomAnchor a;
    int row = -1;
    if (point) {
        const float x = static_cast<float>(point->x), y = static_cast<float>(point->y);
        if (x >= list.left && x < list.right && y >= list.top && y < list.bottom) {
            a.source = s.renderer.ItemFromPointInPane(pane, bounds, x, y);
            row = pane.ViewIndex(a.source);
            a.pointer = row >= 0;
            a.ref_x = x;
            a.ref_y = y;
        }
    }
    if (row < 0 && tab.selected_index >= 0) {
        const int r = pane.ViewIndex(tab.selected_index);
        if (r >= 0 && r < count && on_screen(s.renderer.ItemRectInPane(pane, bounds, r))) {
            row = r;
            a.source = tab.selected_index;
        }
    }
    if (row < 0) {
        // Nothing to follow at the top of the folder: stay at the top rather
        // than centre a middle item and clip the first row.
        if (tab.scroll_y <= 0.5f && tab.scroll_x <= 0.5f) return std::nullopt;
        const auto [first, last] = s.renderer.VisibleRangeInPane(pane, bounds);
        if (first < 0 || last < first) return std::nullopt;
        row = std::clamp((first + last) / 2, 0, count - 1);
        a.source = pane.SourceIndex(row);
    }
    if (a.source < 0) return std::nullopt;
    const D2D1_RECT_F item = s.renderer.ItemRectInPane(pane, bounds, row);
    const float w = item.right - item.left, h = item.bottom - item.top;
    if (w <= 0.0f || h <= 0.0f) return std::nullopt;
    if (a.pointer) {
        a.frac_x = std::clamp((a.ref_x - item.left) / w, 0.0f, 1.0f);
        a.frac_y = std::clamp((a.ref_y - item.top) / h, 0.0f, 1.0f);
    } else {
        a.ref_x = item.left + w * 0.5f;
        a.ref_y = item.top + h * 0.5f;
    }
    return a;
}

// Call with the new view mode set and scroll at 0.
bool RestoreZoomAnchor(AppState& s, app::Tab& tab, const ZoomAnchor& a) {
    ui::PaneViewModel pane;
    MaxScrollForActivePane(s, &pane);
    const int row = pane.ViewIndex(a.source);
    if (row < 0 || row >= static_cast<int>(pane.EntryCount())) return false;
    const D2D1_RECT_F bounds = FocusedPaneRect(s);
    const D2D1_RECT_F item = s.renderer.ItemRectInPane(pane, bounds, row);
    tab.scroll_x += item.left + a.frac_x * (item.right - item.left) - a.ref_x;
    tab.scroll_y += item.top + a.frac_y * (item.bottom - item.top) - a.ref_y;
    ClampScroll(s);
    // A focused anchor that grew past the viewport edge is nudged back in;
    // a pointer anchor stays exactly under the pointer.
    if (!a.pointer && a.source == tab.selected_index) EnsureRowVisible(s, tab, a.source);
    s.scrollTargetX = tab.scroll_x;
    s.scrollTargetY = tab.scroll_y;
    return true;
}

// SetViewMode with an icon size (0 = the mode's preset; other views keep the
// tab's size for later). wall: 1 / 0 the header's photo wall / icons button
// (kept for the folder), -1 keeps the tab's.
void ApplyViewMode(AppState& s, ui::ViewMode mode, float icon_dip, const POINT* anchor_point, int wall = -1, bool remember = true) {
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const bool icons = ui::IsZoomIconMode(mode);
    icon_dip = ui::NormalizeIconDip(mode, icon_dip, s.scale);
    const bool to_wall = wall < 0 ? tab->wall : wall != 0;
    bool save = remember && s.appPrefs.folder_views.Set(tab->current_path, mode);
    if (icons && remember) {
        save = s.appPrefs.folder_views.SetIconDip(tab->current_path, icon_dip) || save;
        if (wall >= 0) save = s.appPrefs.folder_views.SetWall(tab->current_path, to_wall) || save;
        save = s.appPrefs.folder_views.SetLastIcon(tab->current_path, mode, icon_dip) || save;
        tab->last_icon_mode = mode;
        tab->last_icon_dip = icon_dip;
    }
    if (save && s.paneSizeDragging) s.paneSizeSavePending = true;  // written on release
    else if (save) s.appPrefs.Save();
    if (tab->view_mode == mode && (!icons || (tab->icon_dip == icon_dip && tab->wall == to_wall))) return;
    if (s.renameIndex >= 0) HideRenameOverlay(s, false);
    const int old_group = tab->EffectiveGroup();
    const std::optional<ZoomAnchor> anchor = CaptureZoomAnchor(s, *tab, anchor_point);
    tab->view_mode = mode;
    if (icons) {
        tab->icon_dip = icon_dip;
        tab->wall = to_wall;
    }
    // Grouped order applies where groups are drawn (not List, not a photo
    // wall); re-sort when that flips.
    if (tab->EffectiveGroup() != old_group && !fs::IsVirtualPath(tab->current_path))
        RefreshActiveTab(s);
    else if (tab->EffectiveGroup() != old_group && tab->current_path == kNetworkLocationsPath)
        FillNetworkLocationsView(s, *tab);  // grouped order on, or off for List
    ++tab->view_generation;
    tab->scroll_x = 0.0f;
    tab->scroll_y = 0.0f;
    s.scrollTargetY = 0.0f;
    s.scrollAnimating = false;
    // Regrouping re-sorts rows asynchronously, so the anchor would land elsewhere.
    const bool anchored = anchor && tab->EffectiveGroup() == old_group &&
        RestoreZoomAnchor(s, *tab, *anchor);
    if (!anchored && tab->selected_index >= 0) EnsureRowVisible(s, *tab, tab->selected_index);
    ClampScroll(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
} // namespace

void SetViewMode(AppState& s, ui::ViewMode mode, const POINT* anchor_point) {
    ApplyViewMode(s, mode, 0.0f, anchor_point);
}

void SetIconSize(AppState& s, float icon_dip, const POINT* anchor_point) {
    ApplyViewMode(s, ui::IconModeForDip(icon_dip, s.scale), icon_dip, anchor_point);
}

void ShowLastIconSize(AppState& s, const POINT* anchor_point) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const bool known = ui::IsZoomIconMode(tab->last_icon_mode);
    ApplyViewMode(s, known ? tab->last_icon_mode : ui::ViewMode::MediumIcons,
                  known ? tab->last_icon_dip : 0.0f, anchor_point);
}

void ShowIconWall(AppState& s, bool wall, const POINT* anchor_point) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const bool known = ui::IsZoomIconMode(tab->last_icon_mode);
    ApplyViewMode(s, known ? tab->last_icon_mode : ui::ViewMode::MediumIcons,
                  known ? tab->last_icon_dip : 0.0f, anchor_point, wall ? 1 : 0);
}

void TogglePhotoWallDefault(AppState& s, bool from_hint) {
    auto* tab = ActiveTab(s);
    if (!tab || app::FolderPrefKey(tab->current_path).empty()) return;
    const bool enabled = !s.appPrefs.photo_wall_auto;
    s.appPrefs.photo_wall_auto = enabled;
    if (!s.isolatedTest) s.appPrefs.Save();
    // The menu changes the default only. Clicking the suggestion explicitly
    // requests the wall here too, even in a previously customized folder.
    if (s.appPrefs.folder_views.Find(tab->current_path)) {
        if (from_hint && enabled) ShowIconWall(s, true);
        return;
    }
    if (tab->loading || !tab->snapshot) return;
    if (enabled ? !IsPhotoWallFolder(*tab->snapshot) : !tab->wall) return;
    const bool icons = ui::IsZoomIconMode(tab->view_mode);
    ApplyViewMode(s, icons ? tab->view_mode : ui::ViewMode::LargeIcons,
                  icons ? tab->icon_dip : 0.0f, nullptr, enabled ? 1 : 0, false);
}

void ChooseViewMode(AppState& s, ui::ViewMode mode) {
    const app::Tab* tab = ActiveTab(s);
    if (tab && tab->wall && ui::IsZoomIconMode(mode)) ApplyViewMode(s, mode, 0.0f, nullptr, 0);
    else SetViewMode(s, mode);
}

void ZoomIconSize(AppState& s, int step, const POINT* anchor_point, bool leave_icons) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || step == 0) return;
    const auto target = ui::ResolveIconZoom(tab->view_mode, tab->icon_dip,
        tab->last_icon_mode, tab->last_icon_dip, step, s.scale, leave_icons);
    ApplyViewMode(s, target.mode, target.dip, anchor_point);
}

void ShowViewDropdown(AppState& s, int pane_index) {
    if (!EnsureMenu(s)) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    const ui::WindowViewModel vm = BuildVm(s);
    D2D1_RECT_F paneRect = s.renderer.ContentRect(
        static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()));
    if (pane_index >= 0 && pane_index < static_cast<int>(vm.pane_slots.size()))
        paneRect = vm.pane_slots[static_cast<size_t>(pane_index)].rect;
    float filterExpand = 0.0f;
    if (app::Pane* p = PaneAtSlot(s, pane_index)) filterExpand = p->filter_expand;
    else if (s.pane) filterExpand = s.pane->filter_expand;
    D2D1_RECT_F button = s.renderer.PaneViewButtonRect(paneRect, filterExpand);
    if (s.renderer.PaneHeaderFolded()) {
        // Two bands: the view menu opens under the icons button in the tool row.
        const float width = static_cast<float>(s.compositor.Width());
        button = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                            filterExpand).view_icons;
    }
    POINT anchor{ static_cast<LONG>(button.left), static_cast<LONG>(button.bottom) };
    ClientToScreen(s.hwnd, &anchor);
    auto items = app::BuildViewMenu(tab->view_mode, s.showDetailsPanel,
        !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path), tab->wall, s.appPrefs.photo_wall_auto);
    constexpr int kChooseColumns = 34498;
    if (tab->view_mode == ui::ViewMode::Details && !tab->wall && !tab->current_path.empty()) {
        items.back().separator_after = true;
        auto& choose = items.emplace_back();
        choose.command = kChooseColumns;
        choose.text = l10n::Get(l10n::StringId::ColumnPicker);
        choose.glyph = L"\xE8FD";
    }
    items.back().separator_after=true;
    constexpr int kListSettings = 34499;
    auto& settings = items.emplace_back();
    settings.command = kListSettings;
    settings.text = l10n::Get(l10n::StringId::SettingsHubFileListSettings);
    settings.glyph = L"\xE713";
    settings.separator_after = true;
    items.push_back(app::BuildShortcutHints());
    const int cmd = s.menu->TrackPopup(anchor, items);
    if (cmd == kListSettings) OpenSettingsDestination(s, l10n::StringId::SettingsShowHidden);
    else if (cmd == kChooseColumns) ShowPaneColumns(s, anchor, pane_index);
    else if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}

// Drum pickers (group_wheel_ui.cpp) instead of popup menus; false restores the menu.
constexpr bool kSortWheel = true;

void ShowSortDropdown(AppState& s) {
    if (!EnsureMenu(s)) return;
    auto* tab = ActiveTab(s);
    if (!tab) return;
    std::wstring kind;
    app::ParsePulsePath(tab->current_path, &kind, nullptr);
    app::BackgroundViewOptions options;
    options.sort_column = tab->sort_column;
    options.sort_direction = tab->sort_direction;
    options.folder_sort = static_cast<int>(tab->EffectiveFolderSort());
    options.can_sort = kind != L"recent";
    options.indexed_search = (kind == L"search" || kind == L"saved-search") && !tab->content_results;
    options.show_path = kind == L"search" || kind == L"saved-search" || kind == L"recycle";
    options.group_virtual = kind == L"search" || kind == L"saved-search" || app::IsTagViewKind(kind) || kind == L"recycle";
    options.can_group = !tab->content_results &&
        ((!tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path)) || kind == L"recent" ||
         options.group_virtual);
    options.group_by = tab->group_by;
    if (s.renderer.InlineCommands()) {
        // Two bands (v7): the view group's last button is one menu for 排序 · 分组 · 筛选.
        constexpr int kFilterCommand = 36920;
        const float width = static_cast<float>(s.compositor.Width());
        const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                       s.pane ? s.pane->filter_expand : 0.0f);
        POINT anchor{static_cast<LONG>(layout.sort.left), static_cast<LONG>(layout.sort.bottom)};
        ClientToScreen(s.hwnd, &anchor);
        auto items = app::BuildSortMenu(options);
        if (!items.empty()) items.back().separator_after = true;
        items.push_back(app::BuildGroupMenu(options));
        ui::FluentMenuItem filter;
        filter.command = kFilterCommand;
        filter.text = l10n::Get(l10n::StringId::ToolbarFilter);
        filter.glyph = L"\xE71C";
        filter.shortcut = app::ShownShortcut(L"Ctrl+F");
        items.push_back(std::move(filter));
        const int cmd = s.menu->TrackPopup(anchor, std::move(items));
        if (cmd == kFilterCommand) ShowFilterEditor(s);
        else if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
        return;
    }
    if constexpr (kSortWheel) {
        if (options.can_sort) {       // not sortable: keep the menu with its disabled rows
            OpenSortWheel(s);
            return;
        }
    }
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width,s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                   s.pane ? s.pane->filter_expand : 0.0f);
    POINT anchor{static_cast<LONG>(layout.sort.left),static_cast<LONG>(layout.sort.bottom)};
    ClientToScreen(s.hwnd,&anchor);
    // Grouping has its own toolbar button, so the Sort dropdown is sort-only.
    auto sort_items = app::BuildSortMenu(options);
    const int cmd = s.menu->TrackPopup(anchor,std::move(sort_items));
    if (cmd != app::CmdNone) DispatchMenuCommand(s,cmd);
}

// Drum picker (group_wheel_ui.cpp) instead of the popup menu; false restores the menu.
constexpr bool kGroupWheel = true;

void ShowGroupDropdown(AppState& s) {
    if (!EnsureMenu(s)) return;
    auto* tab = ActiveTab(s);
    if (!tab) return;
    app::BackgroundViewOptions options;
    options.can_group = s.renderer.ToolbarGroup() >= 0;
    options.group_by = tab->group_by;
    {
        std::wstring kind;
        app::ParsePulsePath(tab->current_path, &kind, nullptr);
        options.group_virtual = kind == L"search" || kind == L"saved-search" || app::IsTagViewKind(kind) || kind == L"recycle";
        options.can_apply_group_all = !tab->content_results && !tab->current_path.empty() &&
                                      !fs::IsVirtualPath(tab->current_path);
    }
    if (!options.can_group) return;
    if constexpr (kGroupWheel) {
        OpenGroupWheel(s);
    } else {
        const float width = static_cast<float>(s.compositor.Width());
        const float left = s.renderer.EffectiveSidebarWidth(width);
        const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                       s.pane ? s.pane->filter_expand : 0.0f);
        POINT anchor{static_cast<LONG>(layout.group.left), static_cast<LONG>(layout.group.bottom)};
        ClientToScreen(s.hwnd, &anchor);
        const int cmd = s.menu->TrackPopup(anchor, app::BuildGroupMenu(options).children);
        if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
    }
}

std::vector<ui::SelectionChipAction> SelectionChipActions(AppState& s) {
    // Rebuilt only when the selection or the Pulse menu settings change: the
    // item menu reads tag states and Quick Access targets of the selection.
    struct Cache {
        const AppState* state = nullptr;
        const app::Tab* tab = nullptr;
        std::wstring path;
        std::vector<int> selected;   // the folder items depend on the whole selection
        const void* snapshot = nullptr;  // a drive unlocked or ejected: same rows, new verbs
        uint64_t hidden = 0;
        std::vector<std::wstring> tools;
        std::vector<std::wstring> selection;
        app::BuiltinMenuOrder order;
        bool two_band = false;
        int cap = 0;
        std::vector<ui::SelectionChipAction> actions;
    };
    static Cache cache;
    app::Tab* tab = ActiveTab(s);
    if (!tab || tab->SelectedCount() == 0) return {};
    std::vector<int> selected = tab->SelectedIndices();
    app::BuiltinMenuOrder order = s.ctxMenuPrefs.BuiltinOrder(app::BuiltinMenuSurface::Item);
    // Two bands (commands in the address row): the toolbar's pins sit in More, so
    // cut / copy / rename / delete come to the floating chip, ahead of the user's list.
    const bool two_band = s.renderer.InlineCommands();
    if (cache.state == &s && cache.two_band == two_band && cache.tab == tab && cache.path == tab->current_path &&
        cache.selected == selected && cache.snapshot == tab->snapshot.get() &&
        cache.hidden == s.ctxMenuPrefs.builtin_hidden && cache.order == order &&
        cache.tools == s.appPrefs.toolbar_tools && cache.selection == s.appPrefs.toolbar_selection &&
        cache.cap == s.appPrefs.selection_chip_cap)
        return cache.actions;
    cache.state = &s;
    cache.tab = tab;
    cache.path = tab->current_path;
    cache.selected = std::move(selected);
    cache.snapshot = tab->snapshot.get();
    cache.hidden = s.ctxMenuPrefs.builtin_hidden;
    cache.tools = s.appPrefs.toolbar_tools;
    cache.selection = s.appPrefs.toolbar_selection;
    cache.order = std::move(order);
    cache.two_band = two_band;
    cache.cap = s.appPrefs.selection_chip_cap;
    // Place of each catalog action in the user's list (自定义工具栏 → 选中时); -1: left out.
    std::vector<int> kept(app::kSelectionActionCount, -1);
    for (size_t i = 0; i < cache.selection.size(); ++i) {
        const int at = app::SelectionActionIndex(cache.selection[i]);
        if (at >= 0) kept[static_cast<size_t>(at)] = static_cast<int>(i);
    }
    cache.actions.clear();
    // The chip is its own surface: rows hidden from the right-click menu
    // (Settings > Pulse menu) still belong here, so it reads the full item menu.
    auto items = BuildFinderItemMenu(s, false, L"");
    for (const auto& item : items) {
        if (!item.enabled || item.command == app::CmdNone || !item.children.empty() ||
            !item.quick_swatches.empty() || item.glyph.empty())
            continue;
        const app::BuiltinMenuItem builtin = app::BuiltinItemForCommand(item.command);
        // Selection-only rows the item menu adds on its own (2+ items, two
        // folders, search results) are not in the builtin catalog but belong here.
        // Drive / network / Recycle Bin verbs (AdaptItemMenu) likewise.
        const bool selection_row = item.command == app::CmdBatchRename ||
            item.command == app::CmdGroupIntoFolder || item.command == app::CmdDissolveFolder ||
            item.command == app::CmdCompareSideBySide || item.command == app::CmdOpenPath ||
            item.command == app::CmdUnlockDrive || item.command == app::CmdEjectDrive ||
            item.command == app::CmdDisconnectDrive || item.command == app::CmdMapNetworkDrive ||
            item.command == app::CmdUnpinNetwork || item.command == app::CmdRestoreRecycle ||
            item.command == app::CmdForgetNetworkRecent || item.command == app::CmdRenameNetwork;
        if ((builtin == app::BuiltinMenuItem::Count && !selection_row) ||
            builtin == app::BuiltinMenuItem::Undo || builtin == app::BuiltinMenuItem::SelectCommands)
            continue;
        // Pinning lives in the chip's 固定到… menu.
        if (item.command == app::CmdPinQuickAccess || item.command == app::CmdUnpinQuickAccess ||
            item.command == app::CmdPinWorkspace || item.command == app::CmdPinNetwork)
            continue;
        // Already pinned to the toolbar (自定义工具栏): not twice in one row.
        bool pinned = false;
        if (!two_band) for (const auto& id : cache.tools) {
            const int tool = app::ToolbarToolIndex(id);
            pinned = pinned || (tool >= 0 && !kToolbarTools[tool].toggle && kToolbarTools[tool].command == item.command);
        }
        if (pinned) continue;
        const bool clipboard = item.command == app::CmdCut || item.command == app::CmdCopy ||
                               item.command == app::CmdRename || item.command == app::CmdDelete;
        const int listed = SelectionActionFor(item.command);
        if (listed >= 0 && kept[static_cast<size_t>(listed)] < 0 && !(two_band && clipboard)) continue;
        ui::SelectionChipAction action;
        action.command = item.command;
        action.glyph = item.glyph;
        action.label = item.text;
        action.label = WithoutEllipsis(std::move(action.label));
        action.name = action.label;
        if (!item.shortcut.empty()) action.label += L" (" + item.shortcut + L")";
        action.situational = SituationalSelectionCommand(item.command);
        if (action.situational && listed >= 0) {
            // The tooltip says why it is here (多选时, 两个文件夹时, ...).
            switch (kSelectionActions[static_cast<size_t>(listed)].hint) {
            case kSelHintMulti: action.why = l10n::Get(l10n::StringId::ToolbarSelHintMulti); break;
            case kSelHintTwoFolders: action.why = l10n::Get(l10n::StringId::ToolbarSelHintTwoFolders); break;
            case kSelHintFolders: action.why = l10n::Get(l10n::StringId::ToolbarSelHintFolders); break;
            case kSelHintSearch: action.why = l10n::Get(l10n::StringId::ToolbarSelHintSearch); break;
            default: break;
            }
        }
        cache.actions.push_back(std::move(action));
    }
    // Two bands: the item menu keeps cut / copy / rename / delete in its icon
    // row, so the chip takes them from the toolbar's own catalog.
    if (two_band) {
        const app::SelectionCaps caps = SelectionCapsOf(s);
        for (const wchar_t* id : {L"cut", L"copy", L"rename", L"delete"}) {
            const int tool = app::ToolbarToolIndex(id);
            if (tool < 0) continue;
            const ToolbarToolDef& def = kToolbarTools[tool];
            const bool allowed = def.command == app::CmdCut ? caps.cut : def.command == app::CmdCopy ? caps.copy
                               : def.command == app::CmdRename ? caps.rename : caps.del;
            const bool listed = std::any_of(cache.actions.begin(), cache.actions.end(),
                [&def](const ui::SelectionChipAction& a) { return a.command == def.command; });
            if (!allowed || listed) continue;
            ui::SelectionChipAction action;
            action.command = def.command;
            action.glyph = def.glyph;
            action.label = l10n::Get(def.label);
            action.name = action.label;
            if (const auto key = app::ShownShortcut(def.shortcut); !key.empty()) action.label += L" (" + key + L")";
            cache.actions.push_back(std::move(action));
        }
    }
    // Split: copy / move to the other pane (new rule, toolbar redesign §5).
    // 固定到… opens the chip's pin menu, in the user's order (the two bands keep it in More).
    if (const int pin_to = app::SelectionActionIndex(L"pin_to");
        !two_band && pin_to >= 0 && kept[static_cast<size_t>(pin_to)] >= 0) {
        ui::SelectionChipAction action;
        action.command = app::kCmdSelChipPinTo;
        action.glyph = L"\xE718";
        action.label = l10n::Get(l10n::StringId::SelChipPinTo);
        action.name = WithoutEllipsis(action.label);
        cache.actions.push_back(std::move(action));
    }
    if (LiveLayout(s).VisiblePanes().size() > 1 && !IsRecycleTab(tab) && SelectionCapsOf(s).copy) {
        const struct { int command; l10n::StringId label; const wchar_t* glyph; const wchar_t* key; } kTransfer[] = {
            {app::CmdCopyToTarget, l10n::StringId::CopyToTarget, ui::command_icons::kGlyphCopyToPane, L"Ctrl+Alt+C"},
            {app::CmdMoveToTarget, l10n::StringId::MoveToTarget, ui::command_icons::kGlyphMoveToPane, L"Ctrl+Alt+X"},
        };
        for (const auto& t : kTransfer) {
            ui::SelectionChipAction action;
            action.command = t.command;
            action.glyph = t.glyph;
            action.label = l10n::Get(t.label);
            action.name = action.label;
            if (const auto key = app::ShownShortcut(t.key); !key.empty()) action.label += L" (" + key + L")";
            action.situational = true;
            cache.actions.push_back(std::move(action));
        }
    }
    // Drive / network / Recycle Bin verbs first, then the user's order
    // (自定义工具栏 → 选中时); cut / copy / rename / delete already sit on the
    // toolbar. Narrow windows drop actions from the end.
    const auto rank = [&kept, two_band](int command) {
        static constexpr int kContext[] = {
            app::CmdUnlockDrive, app::CmdEjectDrive, app::CmdDisconnectDrive, app::CmdRestoreRecycle,
            app::CmdMapNetworkDrive, app::CmdUnpinNetwork, app::CmdRenameNetwork, app::CmdForgetNetworkRecent,
            // Explicitly enabled folder operations need a visible slot even with all default actions checked.
            app::CmdGroupIntoFolder, app::CmdDissolveFolder,
            app::CmdCopyToTarget, app::CmdMoveToTarget, app::CmdCompareSideBySide, app::CmdBatchRename,
            app::CmdOpenPath,
        };
        for (size_t i = 0; i < std::size(kContext); ++i)
            if (kContext[i] == command) return static_cast<int>(i);
        static constexpr int kClipboard[] = {app::CmdCut, app::CmdCopy, app::CmdRename, app::CmdDelete};
        if (two_band)
            for (size_t i = 0; i < std::size(kClipboard); ++i)
                if (kClipboard[i] == command) return 50 + static_cast<int>(i);
        const int listed = SelectionActionFor(command);
        if (listed >= 0) return 100 + kept[static_cast<size_t>(listed)];
        return 10000;
    };
    std::stable_sort(cache.actions.begin(), cache.actions.end(),
                     [&](const ui::SelectionChipAction& a, const ui::SelectionChipAction& b) {
                         return rank(a.command) < rank(b.command);
                     });
    // Up to 2 situational actions, then up to 4 of the user's (two bands: every
    // slot the situational ones leave).
    std::vector<ui::SelectionChipAction> chosen;
    int situational = 0, common = 0;
    for (auto& action : cache.actions) {
        int& n = action.situational ? situational : common;
        if (static_cast<int>(chosen.size()) >= ui::kSelChipMaxActions) break;
        const int common_cap = two_band ? 6 - situational
            : std::clamp(s.appPrefs.selection_chip_cap, app::kSelectionChipCapMin, app::kSelectionChipCapMax);
        if (n >= (action.situational ? ui::kSelChipSituational : common_cap)) continue;
        ++n;
        chosen.push_back(std::move(action));
    }
    // Anything left out sits in ⋯ (the chip marks it with a dot).
    const bool folded = chosen.size() < cache.actions.size();
    for (auto& action : chosen) action.folded = folded;
    std::stable_partition(chosen.begin(), chosen.end(),
                          [](const ui::SelectionChipAction& a) { return a.situational; });
    // Two bands (v7): 删除 closes the row, after 标签 and 链接, in the danger colour.
    if (two_band) {
        std::stable_partition(chosen.begin(), chosen.end(),
                              [](const ui::SelectionChipAction& a) { return a.command != app::CmdDelete; });
        for (auto& action : chosen) action.danger = action.command == app::CmdDelete;
    }
    cache.actions = std::move(chosen);
    return cache.actions;
}

namespace {
// The count's menu: select more, fewer or alike.
void ShowSelectionChipMenu(AppState& s, POINT anchor) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !EnsureMenu(s)) return;
    constexpr int kKeepFolders = 35101, kKeepFiles = 35102, kSameType = 35103, kClear = 35104;
    constexpr int kCopyNames = 35105;
    const std::vector<int> selected = tab->SelectedIndices();
    const bool listing = tab->snapshot && !tab->content_results;
    int folders = 0, files = 0;
    std::wstring ext;
    bool one_ext = true;
    if (listing) {
        for (int index : selected) {
            if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount()) continue;
            const fs::DirEntry& e = tab->EntryAt(static_cast<size_t>(index));
            if (e.is_dir) { ++folders; one_ext = false; continue; }
            ++files;
            const size_t dot = e.name.rfind(L'.');
            const std::wstring mine = dot == std::wstring::npos || dot == 0 ? std::wstring() : e.name.substr(dot);
            if (files == 1) ext = mine;
            else if (_wcsicmp(ext.c_str(), mine.c_str()) != 0) one_ext = false;
        }
    }
    std::vector<ui::FluentMenuItem> items;
    const auto row = [&items](int command, std::wstring text, const wchar_t* glyph, const wchar_t* key = nullptr) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = std::move(text);
        item.glyph = glyph;
        if (key) item.shortcut = app::ShownShortcut(key);
        items.push_back(std::move(item));
    };
    row(app::CmdSelectAll, l10n::Get(l10n::StringId::SelectAll), L"\xE8B3", L"Ctrl+A");
    row(app::CmdInvertSelection, l10n::Get(l10n::StringId::InvertSelection), L"\xE8AB");
    row(app::CmdSelectWildcard, l10n::Get(l10n::StringId::SelectWildcard), ui::command_icons::kGlyphSelectWild,
        L"Ctrl+Shift+A");
    items.back().separator_after = true;
    if (folders > 0 && files > 0) {
        row(kKeepFolders, l10n::Get(l10n::StringId::SelKeepFolders), L"\xE8B7");
        row(kKeepFiles, l10n::Get(l10n::StringId::SelKeepFiles), L"\xE8A5");
    }
    if (files > 0 && one_ext && !ext.empty()) {
        std::wstring text = l10n::Get(l10n::StringId::SelSameType);
        if (const size_t at = text.find(L"%s"); at != std::wstring::npos) text.replace(at, 2, ext);
        row(kSameType, std::move(text), L"\xE8A5");
    }
    items.back().separator_after = true;
    if (!selected.empty()) {
        row(kCopyNames, l10n::Get(l10n::StringId::SelCopyNames), L"\xE8C8");
        items.back().separator_after = true;
    }
    row(kClear, l10n::Get(l10n::StringId::ClearSelectionEsc), L"\xE711");
    const int cmd = s.menu->TrackPopup(anchor, std::move(items));
    if (cmd == app::CmdNone) return;
    if (cmd == kCopyNames) {
        // One name a line, in the list's order.
        std::wstring names;
        for (const auto& path : SelectedFullPaths(*tab)) {
            const size_t slash = path.find_last_of(L"\\/");
            if (!names.empty()) names += L"\r\n";
            names += slash == std::wstring::npos ? path : path.substr(slash + 1);
        }
        if (!names.empty()) ops::WriteClipboardText(names);
        return;
    }
    if (cmd == kClear) {
        tab->ClearSelection();
        s.listSelection.ClearDeferred();
    } else if (cmd == kKeepFolders || cmd == kKeepFiles) {
        std::vector<int> keep;
        for (int index : selected)
            if (index >= 0 && static_cast<size_t>(index) < tab->EntryCount() &&
                tab->EntryAt(static_cast<size_t>(index)).is_dir == (cmd == kKeepFolders))
                keep.push_back(index);
        tab->SelectIndices(keep);
    } else if (cmd == kSameType) {
        std::vector<int> same;
        for (size_t i = 0; i < tab->EntryCount(); ++i) {
            const fs::DirEntry& e = tab->EntryAt(i);
            if (e.is_dir || !tab->EntryVisible(static_cast<int>(i)) || e.name.size() <= ext.size()) continue;
            if (_wcsicmp(e.name.c_str() + (e.name.size() - ext.size()), ext.c_str()) == 0) same.push_back(static_cast<int>(i));
        }
        tab->SelectIndices(same);
    } else {
        DispatchMenuCommand(s, cmd);
        return;
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// 固定到…: 收藏夹, 快速访问, 工作区, 网络位置 (the last three when the item
// menu offers them for this selection).
void ShowSelectionPinMenu(AppState& s, POINT anchor) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !EnsureMenu(s)) return;
    constexpr int kFavorites = 35110, kToolbarApp = 35111;
    struct Target { std::wstring path; bool dir; };
    std::vector<Target> targets;
    bool all_starred = true;
    for (int index : tab->SelectedIndices()) {
        const std::wstring path = EntryFullPath(*tab, index);
        if (path.empty()) continue;
        const bool dir = index >= 0 && static_cast<size_t>(index) < tab->EntryCount() &&
            tab->EntryAt(static_cast<size_t>(index)).is_dir;
        all_starred = all_starred && s.places.IsStarred(path);
        targets.push_back({path, dir});
    }
    std::vector<ui::FluentMenuItem> items;
    if (!targets.empty()) {
        ui::FluentMenuItem star;
        star.command = kFavorites;
        star.text = l10n::Get(all_starred ? l10n::StringId::Unstar : l10n::StringId::Star);
        star.glyph = all_starred ? L"\xE735" : ui::command_icons::kGlyphPinFavorites;
        items.push_back(std::move(star));
    }
    // One program (or a shortcut, checked when picked) not pinned yet joins
    // the toolbar's apps, like dropping it on the apps' label.
    std::wstring program;
    if (targets.size() == 1 && !targets.front().dir) {
        const std::wstring& path = targets.front().path;
        if ((app::ToolbarFileExt(path) == L".lnk" || ui::IsDropLaunchProgram(path)) &&
            !app::ProgramListHas(s.appPrefs.toolbar_apps, path))
            program = path;
    }
    if (!program.empty()) {
        ui::FluentMenuItem pin;
        pin.command = kToolbarApp;
        pin.text = l10n::Get(l10n::StringId::PinToToolbar);
        pin.glyph = ui::command_icons::kGlyphPinToolbar;
        pin.enabled = s.appPrefs.toolbar_apps.size() < app::kMaxToolbarApps;
        items.push_back(std::move(pin));
    }
    for (const auto& item : BuildFinderItemMenu(s, false, L"")) {
        const wchar_t* glyph = nullptr;
        switch (item.command) {
        case app::CmdPinQuickAccess: case app::CmdUnpinQuickAccess: glyph = ui::command_icons::kGlyphPinQuickAccess; break;
        case app::CmdPinWorkspace: glyph = ui::command_icons::kGlyphPinWorkspace; break;
        case app::CmdPinNetwork: glyph = ui::command_icons::kGlyphPinNetwork; break;
        default: break;
        }
        if (!glyph || !item.enabled) continue;
        ui::FluentMenuItem row;
        row.command = item.command;
        row.text = WithoutEllipsis(item.text);
        row.glyph = glyph;
        row.checked = item.checked;
        items.push_back(std::move(row));
    }
    if (items.empty()) return;
    const int cmd = s.menu->TrackPopup(anchor, std::move(items));
    if (cmd == app::CmdNone) return;
    if (cmd == kFavorites) {
        for (const auto& t : targets)
            if (all_starred || !s.places.IsStarred(t.path))
                ToggleStarred(s, t.path, t.dir ? app::PlaceItemKind::Folder : app::PlaceItemKind::File);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    if (cmd == kToolbarApp) {
        const app::ToolbarAppInfo info = app::DescribeToolbarAppNow(program);
        if (!info.exe.empty() && ui::IsDropLaunchProgram(info.exe)) PinToolbarApp(s, program);
        return;
    }
    if (HandleQuickAccessCommand(s, cmd, QuickAccessTargets(tab, false))) return;
    DispatchMenuCommand(s, cmd);
}
} // namespace

void RunToolbarSelectionAction(AppState& s, int action) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || tab->SelectedCount() == 0 || action < 0) return;
    if (action == ui::kSelChipClear) {
        // Same as Esc in the list.
        tab->ClearSelection();
        s.listSelection.ClearDeferred();
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return;
    }
    // Menus and pickers open under the clicked chip button.
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                   s.pane ? s.pane->filter_expand : 0.0f);
    const auto actions = SelectionChipActions(s);
    auto chip = s.renderer.SelectionChipAt(layout, width, static_cast<int>(tab->SelectedCount()),
                                           static_cast<int>(actions.size()));
    if (chip.chip.right <= chip.chip.left)
        chip = s.renderer.FloatingSelectionChip(width, static_cast<float>(s.compositor.Height()),
                                                static_cast<int>(tab->SelectedCount()), static_cast<int>(actions.size()));
    const D2D1_RECT_F button = action == ui::kSelChipLabel ? chip.label
        : chip.buttons[static_cast<size_t>(std::min(action, ui::kSelChipClear))];
    POINT anchor{static_cast<LONG>(button.left), static_cast<LONG>(button.bottom)};
    ClientToScreen(s.hwnd, &anchor);
    if (action == ui::kSelChipLabel) {
        ShowSelectionChipMenu(s, anchor);
        return;
    }
    if (action == ui::kSelChipPin) {
        ShowSelectionPinMenu(s, anchor);
        return;
    }
    if (action == ui::kSelChipMore) {
        POINT top_right{static_cast<LONG>(button.right), static_cast<LONG>(button.top)};
        ClientToScreen(s.hwnd, &top_right);
        ShowItemContextMenu(s, anchor, RECT{anchor.x, top_right.y, top_right.x, anchor.y});
        return;
    }
    if (action >= static_cast<int>(actions.size())) return;
    const int cmd = actions[static_cast<size_t>(action)].command;
    if (HandleQuickAccessCommand(s, cmd, QuickAccessTargets(tab, false))) return;
    if (cmd == app::kCmdSelChipPinTo) ShowSelectionPinMenu(s, anchor);
    else if (cmd == app::CmdTags) ShowTagPicker(s, anchor);
    else DispatchMenuCommand(s, cmd);
}

namespace {
// The chip change a snack's 撤销 restores (one level, like the other snacks).
struct SelChipUndo { bool armed = false; std::vector<std::wstring> selection; int cap = 0; };
SelChipUndo& SelChipUndoState() { static SelChipUndo undo; return undo; }
void SaveSelectionChip(AppState& s) {
    if (!s.isolatedTest) s.appPrefs.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
// The catalog id (toolbar_selection.h) of a drawn chip action; empty for
// actions outside the user's list (drive verbs, copy / move to the other pane).
std::wstring SelChipIdAt(const AppState& s, const std::vector<ui::SelectionChipAction>& actions, int i) {
    if (i < 0 || i >= static_cast<int>(actions.size())) return {};
    const int at = SelectionActionFor(actions[static_cast<size_t>(i)].command);
    if (at < 0) return {};
    const std::wstring id(app::kSelectionActionIds[static_cast<size_t>(at)]);
    const auto& list = s.appPrefs.toolbar_selection;
    return std::find(list.begin(), list.end(), id) != list.end() ? id : std::wstring();
}
void CommitSelectionChip(AppState& s, SelChipUndo before, std::wstring snack) {
    if (s.appPrefs.toolbar_selection == before.selection && s.appPrefs.selection_chip_cap == before.cap) return;
    SaveSelectionChip(s);
    if (snack.empty()) return;
    SelChipUndoState() = std::move(before);
    s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo, std::move(snack), {},
                                   {{l10n::Get(l10n::StringId::SnackUndo), WM_SELCHIP_UNDO}});
}
void RemoveSelChipId(AppState& s, const std::wstring& id, const std::wstring& name) {
    auto& list = s.appPrefs.toolbar_selection;
    const auto it = std::find(list.begin(), list.end(), id);
    if (id.empty() || it == list.end()) return;
    SelChipUndo before{true, list, s.appPrefs.selection_chip_cap};
    list.erase(it);
    std::wstring text = l10n::Get(l10n::StringId::SelChipRemoved);
    if (const size_t at = text.find(L"%s"); at != std::wstring::npos) text.replace(at, 2, name);
    CommitSelectionChip(s, std::move(before), std::move(text));
}
} // namespace

void HandleSelectionChipUndo(AppState& s) {
    SelChipUndo& undo = SelChipUndoState();
    if (!undo.armed) return;
    undo.armed = false;
    s.appPrefs.toolbar_selection = undo.selection;
    s.appPrefs.selection_chip_cap = undo.cap;
    SaveSelectionChip(s);
}

// A drag in the chip moved drawn action `from` onto the slot of `to`: the
// user's actions keep their drawn order, hidden ones keep their list slots.
void ReorderSelectionChip(AppState& s, int from, int to) {
    const auto actions = SelectionChipActions(s);
    const std::wstring moved = SelChipIdAt(s, actions, from), target = SelChipIdAt(s, actions, to);
    if (moved.empty() || target.empty() || moved == target) return;
    std::vector<std::wstring> drawn;
    for (int i = 0; i < static_cast<int>(actions.size()); ++i)
        if (const std::wstring id = SelChipIdAt(s, actions, i); !id.empty() && !actions[static_cast<size_t>(i)].situational)
            drawn.push_back(id);
    const auto a = std::find(drawn.begin(), drawn.end(), moved), b = std::find(drawn.begin(), drawn.end(), target);
    if (a == drawn.end() || b == drawn.end()) return;
    const size_t ia = static_cast<size_t>(a - drawn.begin()), ib = static_cast<size_t>(b - drawn.begin());
    drawn.erase(drawn.begin() + static_cast<std::ptrdiff_t>(ia));
    drawn.insert(drawn.begin() + static_cast<std::ptrdiff_t>(ib), moved);
    auto& list = s.appPrefs.toolbar_selection;
    SelChipUndo before{true, list, s.appPrefs.selection_chip_cap};
    size_t next = 0;
    for (auto& id : list)
        if (std::find(drawn.begin(), drawn.end(), id) != drawn.end() && next < drawn.size()) id = drawn[next++];
    CommitSelectionChip(s, std::move(before), {});
}

void RemoveSelectionChipAction(AppState& s, int index) {
    const auto actions = SelectionChipActions(s);
    if (index < 0 || index >= static_cast<int>(actions.size())) return;
    RemoveSelChipId(s, SelChipIdAt(s, actions, index), actions[static_cast<size_t>(index)].name);
}

// Right-click on the selection chip: move or drop the action under the
// pointer (a situational one: stop suggesting it), 显示数量, 自定义选中区…
// and 恢复默认.
void ShowSelectionChipContextMenu(AppState& s, POINT anchor, int index) {
    if (!EnsureMenu(s)) return;
    constexpr int kLeft = 35121, kRight = 35122, kRemove = 35123, kReset = 35125, kCapBase = 35130;
    const auto actions = SelectionChipActions(s);
    const bool on_action = index >= 0 && index < ui::kSelChipPin && index < static_cast<int>(actions.size());
    const std::wstring id = on_action ? SelChipIdAt(s, actions, index) : std::wstring();
    const bool situational = on_action && actions[static_cast<size_t>(index)].situational;
    const auto neighbour = [&](int step) -> int {
        const int j = index + step;
        if (j < 0 || j >= static_cast<int>(actions.size()) || actions[static_cast<size_t>(j)].situational ||
            SelChipIdAt(s, actions, j).empty()) return -1;
        return j;
    };
    const int left = !id.empty() && !situational ? neighbour(-1) : -1;
    const int right = !id.empty() && !situational ? neighbour(1) : -1;
    std::vector<ui::FluentMenuItem> items;
    const auto row = [&items](int command, l10n::StringId text, const wchar_t* glyph) -> ui::FluentMenuItem& {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(text);
        item.glyph = glyph;
        items.push_back(std::move(item));
        return items.back();
    };
    if (!id.empty() && !situational) {
        row(kLeft, l10n::StringId::SelChipMoveLeft, L"\xE76B").enabled = left >= 0;
        row(kRight, l10n::StringId::SelChipMoveRight, L"\xE76C").enabled = right >= 0;
        row(kRemove, l10n::StringId::SelChipRemove, L"\xE738").separator_after = true;
    } else if (!id.empty()) {
        row(kRemove, l10n::StringId::SelChipMute, L"\xE738").separator_after = true;
    }
    ui::FluentMenuItem cap;
    cap.text = l10n::Get(l10n::StringId::SelChipShowCount);
    cap.glyph = L"\xE8FD";
    for (int n = app::kSelectionChipCapMin; n <= app::kSelectionChipCapMax; ++n) {
        ui::FluentMenuItem choice;
        choice.command = kCapBase + n;
        choice.text = std::to_wstring(n);
        choice.radio_group = true;
        choice.radio = s.appPrefs.selection_chip_cap == n;
        cap.children.push_back(std::move(choice));
    }
    items.push_back(std::move(cap));
    row(app::kCmdSelChipCustomize, l10n::StringId::SelChipCustomize, L"\xE713");
    row(kReset, l10n::StringId::RestoreDefaults, L"\xE72C");
    const int cmd = s.menu->TrackPopup(anchor, std::move(items));
    if (cmd == app::kCmdSelChipCustomize) { ShowToolbarCustomize(s, 1); return; }
    if (cmd == kLeft && left >= 0) { ReorderSelectionChip(s, index, left); return; }
    if (cmd == kRight && right >= 0) { ReorderSelectionChip(s, index, right); return; }
    if (cmd == kRemove) { RemoveSelChipId(s, id, actions[static_cast<size_t>(index)].name); return; }
    SelChipUndo before{true, s.appPrefs.toolbar_selection, s.appPrefs.selection_chip_cap};
    if (cmd == kReset) {
        s.appPrefs.toolbar_selection = app::DefaultToolbarSelection();
        s.appPrefs.selection_chip_cap = app::kSelectionChipCapDefault;
        CommitSelectionChip(s, std::move(before), l10n::Get(l10n::StringId::SelChipResetDone));
    } else if (cmd > kCapBase && cmd <= kCapBase + app::kSelectionChipCapMax) {
        s.appPrefs.selection_chip_cap = cmd - kCapBase;
        CommitSelectionChip(s, std::move(before), {});
    }
}

namespace {
// A press on one of the user's chip actions: a click, or (past 5 DIP) a drag
// that reorders them; dropped 28 DIP above or below the chip it is removed.
struct SelChipDrag {
    bool down = false, active = false, out = false;
    int index = -1, target = -1, first = -1, last = -1;   // first / last: the user's drawn actions
    POINT start{};
    std::vector<D2D1_RECT_F> buttons;                      // the chip as drawn at the press
};
SelChipDrag g_chip_drag;
void PushSelectionChipDrag(AppState& s, float dx, float dy) {
    ui::SelectionChipDragState state;
    if (g_chip_drag.active) {
        state.index = g_chip_drag.index;
        state.target = g_chip_drag.target;
        state.dx = dx;
        state.dy = dy;
        state.out = g_chip_drag.out;
    }
    ui::SetSelectionChipDrag(&s.renderer, state);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
} // namespace

bool SelectionChipDragging() { return g_chip_drag.down; }

bool BeginSelectionChipDrag(AppState& s, int index, POINT pt) {
    const app::Tab* tab = ActiveTab(s);
    if (!tab || index < 0 || index >= ui::kSelChipPin || s.renderer.SelectionChipFloats() || s.renameIndex >= 0) return false;
    const auto actions = SelectionChipActions(s);
    if (index >= static_cast<int>(actions.size()) || actions[static_cast<size_t>(index)].situational ||
        SelChipIdAt(s, actions, index).empty()) return false;
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                   s.pane ? s.pane->filter_expand : 0.0f);
    const auto chip = s.renderer.SelectionChipAt(layout, width, static_cast<int>(tab->SelectedCount()),
                                                 static_cast<int>(actions.size()));
    SelChipDrag d;
    d.down = true;
    d.index = d.target = index;
    d.start = pt;
    for (int i = 0; i < ui::kSelChipPin; ++i) {
        const D2D1_RECT_F b = chip.buttons[static_cast<size_t>(i)];
        d.buttons.push_back(b);
        if (b.right <= b.left || i >= static_cast<int>(actions.size()) || actions[static_cast<size_t>(i)].situational ||
            SelChipIdAt(s, actions, i).empty()) continue;
        if (d.first < 0) d.first = i;
        d.last = i;
    }
    const D2D1_RECT_F& own = d.buttons[static_cast<size_t>(index)];
    if (d.first < 0 || own.right <= own.left) return false;
    g_chip_drag = std::move(d);
    SetCapture(s.hwnd);
    return true;
}

void MoveSelectionChipDrag(AppState& s, POINT pt) {
    SelChipDrag& d = g_chip_drag;
    if (!d.down) return;
    const float dx = static_cast<float>(pt.x - d.start.x), dy = static_cast<float>(pt.y - d.start.y);
    if (!d.active) {
        if (std::hypot(dx, dy) < 5.0f * s.scale) return;
        d.active = true;
    }
    d.out = std::fabs(dy) > 28.0f * s.scale;
    const D2D1_RECT_F& from = d.buttons[static_cast<size_t>(d.index)];
    const float cx = (from.left + from.right) * 0.5f + dx;
    int target = d.first;
    for (int i = d.first; i <= d.last; ++i) {
        const D2D1_RECT_F& b = d.buttons[static_cast<size_t>(i)];
        if (b.right > b.left && cx > b.left) target = i;
    }
    d.target = d.out ? d.index : target;
    PushSelectionChipDrag(s, dx, dy);
}

void EndSelectionChipDrag(AppState& s, bool cancel) {
    const SelChipDrag d = g_chip_drag;
    if (!d.down) return;
    g_chip_drag = SelChipDrag{};
    if (GetCapture() == s.hwnd) ReleaseCapture();
    PushSelectionChipDrag(s, 0.0f, 0.0f);
    if (cancel) return;
    if (!d.active) RunToolbarSelectionAction(s, d.index);   // a click
    else if (d.out) RemoveSelectionChipAction(s, d.index);
    else if (d.target != d.index) ReorderSelectionChip(s, d.index, d.target);
}

std::vector<ui::FluentMenuItem> BuildToolbarMoreItems(AppState& s) {
    auto* tab=ActiveTab(s);
    if (!tab) return {};
    const float width=static_cast<float>(s.compositor.Width());
    // The toolbar as drawn: an open filter folds pins in here too.
    const auto layout=s.renderer.ToolbarLayoutAt(width,s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                 s.pane ? s.pane->filter_expand : 0.0f);
    // The customize button (T5, in place of More): pins without room on the
    // toolbar (all of them in the narrow tier) come first, in a menu that
    // ends in 自定义工具栏…; with none folded it opens the popover directly.
    std::vector<ui::FluentMenuItem> items;
    // Pinned commands without room on the toolbar (all of them when narrow).
    if (width < 600 * s.scale) {
        ui::FluentMenuItem settings;
        settings.command = app::CmdSettings; settings.text = l10n::Get(l10n::StringId::Settings);
        settings.glyph = L"\xE713"; items.push_back(std::move(settings));
        ui::FluentMenuItem theme;
        theme.command = app::CmdToolbarToolBase + app::ToolbarToolIndex(L"theme");
        theme.text = l10n::Get(l10n::StringId::TooltipToggleTheme); theme.glyph = L"\xE793";
        items.push_back(std::move(theme));
        ui::FluentMenuItem windows;
        windows.command = -6100; windows.text = l10n::Get(l10n::StringId::WindowManage);
        windows.glyph = L"\xE8A7"; windows.separator_after = true; items.push_back(std::move(windows));
    }
    const auto pins=ToolbarPinActions(s);
    const uint64_t separators=app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools);
    size_t pin=0;
    bool pending_separator=false;
    bool previous_pin=false;
    for (const auto& id : s.appPrefs.toolbar_tools) {
        const int tool=app::ToolbarToolIndex(id);
        if (!app::IsToolbarTool(id) || pin>=pins.size()) continue;
        const size_t slot=pin++;
        pending_separator |= slot<64 && (separators>>slot & 1);
        if (!pins[slot].visible) continue;
        const bool separator_before=previous_pin && pending_separator;
        previous_pin=true;
        pending_separator=false;
        if (slot<layout.pins.size() && layout.pins[slot].right>layout.pins[slot].left) continue;
        // The user's groups carry over into the menu as separator lines.
        if (!items.empty() && separator_before) items.back().separator_after=true;
        if (tool < 0) {
            ui::FluentMenuItem item;
            item.command = pins[slot].command; item.text = pins[slot].label;
            item.glyph = pins[slot].glyph; item.enabled = pins[slot].enabled;
            AddNativePinAction(s, item);
            items.push_back(std::move(item));
            continue;
        }
        const ToolbarToolDef& def=kToolbarTools[tool];
        ui::FluentMenuItem item;
        item.command=pins[slot].command; item.text=l10n::Get(def.label);
        item.drag_command=tool+1;
        item.glyph=def.glyph; item.shortcut=L"\u22EE";
        item.enabled=pins[slot].enabled;
        item.checked=pins[slot].checked;
        item.glyph=pins[slot].glyph;
        if (id==L"split") {   // the split menu itself, as a flyout
            item.command=app::CmdNone;
            item.checked=false;
            item.shortcut.clear();   // a flyout row would show it before the chevron
            item.children=app::BuildSplitMenu(static_cast<int>(LayoutOf(s)));
        }
        items.push_back(std::move(item));
    }
    // Unpinned commands: the ones just taken off the toolbar first, then the
    // rest in toolbar order, capped so the menu stays short.
    std::vector<size_t> unpinned;
    for (const auto& id : RecentlyUnpinned(s)) {
        const int index = app::ToolbarToolIndex(id);
        if (index >= 0 && !ToolbarToolPinned(s, id)) unpinned.push_back(static_cast<size_t>(index));
    }
    for (size_t tool = 0; tool < app::kToolbarToolCount && unpinned.size() < kMoreUnpinnedMax; ++tool)
        if (!ToolbarToolPinned(s, app::kToolbarToolIds[tool]) &&
            std::find(unpinned.begin(), unpinned.end(), tool) == unpinned.end())
            unpinned.push_back(tool);
    if (unpinned.size() > kMoreUnpinnedMax) unpinned.resize(kMoreUnpinnedMax);
    for (const size_t tool : unpinned) {
        const ToolbarToolDef& def = kToolbarTools[tool];
        ui::FluentMenuItem item;
        item.command = ToolbarToolCommand(tool);
        item.text = l10n::Get(def.label);
        item.glyph = def.glyph;
        item.drag_command = static_cast<int>(tool) + 1;
        item.shortcut = L"\u22EE";
        items.push_back(std::move(item));
    }
    const bool shown[]{s.appPrefs.toolbar_show_sort,s.appPrefs.toolbar_show_filter,s.appPrefs.toolbar_show_group};
    const l10n::StringId view_labels[]{l10n::StringId::ToolbarSort,l10n::StringId::ToolbarFilter,l10n::StringId::ToolbarGroup};
    for(int view=0;view<3;++view) if(!shown[view]) {
        ui::FluentMenuItem item;item.command=35010+view;item.drag_command=1001+view;
        item.text=l10n::Get(view_labels[view]);item.shortcut=L"\u22EE";items.push_back(std::move(item));
    }
    // Pinned apps without room, after the commands (the toolbar order).
    const auto apps=ToolbarAppPins(s);
    for (size_t i=0;i<apps.size();++i) {
        const size_t slot=pins.size()+i;
        if (slot<layout.pins.size() && layout.pins[slot].right>layout.pins[slot].left) continue;
        ui::FluentMenuItem item;
        item.command=app::CmdToolbarAppBase+static_cast<int>(i);
        item.text=apps[i].name;
        item.icon=apps[i].icon;
        // Like the dimmed toolbar icon: still starts the program (RunToolbarApp
        // then passes none of the selected items).
        items.push_back(std::move(item));
    }
    // 网络位置: the page's own actions lead,
    // so ⋯ is a menu there even when every pin fits.
    if (tab->current_path == kNetworkLocationsPath) AppendNetworkMoreItems(s, items);
    auto contributed = extensions::native::CommandRows(s);
    for (auto& row : contributed) {
        if (extensions::native::IsCommandPinned(s, row.command)) continue;
        AddNativePinAction(s, row);
        items.push_back(std::move(row));
    }
    // Everything fits: the button is just 自定义工具栏 (prototype #custBtn).
    if (items.empty()) return {};
    items.back().separator_after=true;
    items.push_back(CustomizeToolbarItem());
    return items;
}

void ShowToolbarMore(AppState& s) {
    if (!EnsureMenu(s) || !ActiveTab(s)) return;
    auto items = BuildToolbarMoreItems(s);
    if (items.empty()) { ShowToolbarCustomize(s, 0); return; }
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
        s.pane ? s.pane->filter_expand : 0.0f);
    POINT anchor{static_cast<LONG>(layout.overflow.left),static_cast<LONG>(layout.overflow.bottom)};
    POINT top{static_cast<LONG>(layout.overflow.left),static_cast<LONG>(layout.overflow.top)};
    POINT right{static_cast<LONG>(layout.overflow.right),static_cast<LONG>(layout.overflow.bottom)};
    ClientToScreen(s.hwnd,&anchor);
    ClientToScreen(s.hwnd,&top);
    ClientToScreen(s.hwnd,&right);
    s.menu->SetDropdownRect({top.x, top.y, right.x, right.y});
    const int cmd=s.menu->TrackPopup(anchor,items);
    if (cmd == -6100) { ShowWindowManagementMenu(s, anchor); return; }
    if (s.menu->DraggedCommand() > 0) {
        BeginToolbarMenuDrag(s, s.menu->DraggedCommand() - 1, s.menu->DragPoint());
        return;
    }
    if (RunToolbarAppMenuCommand(s,cmd)) return;
    if (cmd!=app::CmdNone) DispatchMenuCommand(s,cmd);
}

// Right-click on a pinned tool: group it with a separator, take it off, or
// open 自定义工具栏.
static void ClearToolbarMenuTooltip(AppState& s) {
    s.tooltipText.clear();
    s.hoverSince = 0;
    s.hoverRegion = 0;
    // Refresh the frame copied by the menu's acrylic background.
    InvalidateRect(s.hwnd, nullptr, FALSE);
    UpdateWindow(s.hwnd);
}

void ShowToolbarPinMenu(AppState& s, int slot, POINT screen) {
    if (!EnsureMenu(s) || slot < 0) return;
    const auto only = app::ToolbarToolsOnly(s.appPrefs.toolbar_tools);
    if (static_cast<size_t>(slot) >= only.size()) { ShowToolbarCustomize(s, 0); return; }
    constexpr int kAddSeparator = 35001, kRemoveSeparator = 35002, kRemoveTool = 35003;
    const size_t next = static_cast<size_t>(slot) + 1;
    const bool has_after = next < 64 && (app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools) >> next & 1);
    std::vector<ui::FluentMenuItem> items;
    if (next < only.size()) {
        ui::FluentMenuItem sep;
        sep.command = has_after ? kRemoveSeparator : kAddSeparator;
        sep.text = l10n::Get(has_after ? l10n::StringId::ToolbarRemoveSeparator : l10n::StringId::ToolbarAddSeparator);
        sep.glyph = L"\xE76F";   // a vertical bar between two groups
        items.push_back(std::move(sep));
    }
    ui::FluentMenuItem remove;
    remove.command = kRemoveTool;
    remove.text = l10n::Get(l10n::StringId::ToolbarRemoveTool);
    remove.glyph = L"\xE711";
    remove.separator_after = true;
    items.push_back(std::move(remove));
    items.push_back(CustomizeToolbarItem());
    ClearToolbarMenuTooltip(s);
    const int cmd = s.menu->TrackPopup(screen, std::move(items));
    auto& tools = s.appPrefs.toolbar_tools;
    std::vector<std::wstring> changed = tools;
    if (cmd == kAddSeparator || cmd == kRemoveSeparator)
        changed = app::SetToolbarSeparatorAfter(tools, static_cast<size_t>(slot), cmd == kAddSeparator);
    else if (cmd == kRemoveTool)
        changed = app::RemoveToolbarTool(tools, static_cast<size_t>(slot));
    else if (cmd != app::CmdNone) { DispatchMenuCommand(s, cmd); return; }
    if (changed == tools) return;
    NoteUnpinned(s, tools, changed);
    tools = std::move(changed);
    if (!s.isolatedTest) s.appPrefs.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ShowToolbarViewMenu(AppState& s, ui::HitTestResult::Region region, POINT screen) {
    bool* shown = nullptr;
    switch (region) {
    case ui::HitTestResult::ToolbarSort: shown = &s.appPrefs.toolbar_show_sort; break;
    case ui::HitTestResult::ToolbarGroup:
    case ui::HitTestResult::ToolbarGroupClear: shown = &s.appPrefs.toolbar_show_group; break;
    case ui::HitTestResult::FilterBox:
    case ui::HitTestResult::FilterClear: shown = &s.appPrefs.toolbar_show_filter; break;
    default: return;
    }
    if (!EnsureMenu(s)) return;
    constexpr int kRemoveTool = 35003;
    ui::FluentMenuItem remove;
    remove.command = kRemoveTool;
    remove.text = l10n::Get(l10n::StringId::ToolbarRemoveTool);
    remove.glyph = L"\xE711";
    remove.separator_after = true;
    std::vector<ui::FluentMenuItem> items;
    items.push_back(std::move(remove));
    items.push_back(CustomizeToolbarItem());
    ClearToolbarMenuTooltip(s);
    const int cmd = s.menu->TrackPopup(screen, std::move(items));
    if (cmd == kRemoveTool) {
        *shown = false;
        if (!s.isolatedTest) s.appPrefs.Save();
        InvalidateRect(s.hwnd, nullptr, FALSE);
    } else if (cmd != app::CmdNone) {
        DispatchMenuCommand(s, cmd);
    }
}

void ShowToolbarAppPinMenu(AppState& s, size_t app, POINT screen) {
    auto& apps = s.appPrefs.toolbar_apps;
    if (!EnsureMenu(s) || app >= apps.size()) return;
    constexpr int kAddSeparator = 35001, kRemoveSeparator = 35002, kUnpin = 35003;
    auto& breaks = s.appPrefs.toolbar_app_breaks;
    const std::wstring path = apps[app];
    const bool has_after = app::ToolbarAppBreakAfter(breaks, path);
    std::vector<ui::FluentMenuItem> items;
    if (app + 1 < std::min<size_t>(apps.size(), app::kMaxToolbarApps)) {
        ui::FluentMenuItem sep;
        sep.command = has_after ? kRemoveSeparator : kAddSeparator;
        sep.text = l10n::Get(has_after ? l10n::StringId::ToolbarRemoveSeparator : l10n::StringId::ToolbarAddSeparator);
        sep.glyph = L"\xE76F";
        items.push_back(std::move(sep));
    }
    ui::FluentMenuItem remove;
    remove.command = kUnpin;
    remove.text = l10n::Get(l10n::StringId::ToolbarRemoveTool);
    remove.glyph = L"\xE711";
    remove.separator_after = true;
    items.push_back(std::move(remove));
    items.push_back(CustomizeToolbarItem());
    ClearToolbarMenuTooltip(s);
    const int cmd = s.menu->TrackPopup(screen, std::move(items));
    const auto drop_break = [&] {
        breaks.erase(std::remove_if(breaks.begin(), breaks.end(), [&](const std::wstring& b) {
            return _wcsicmp(b.c_str(), path.c_str()) == 0;
        }), breaks.end());
    };
    if (cmd == kAddSeparator) breaks.push_back(path);
    else if (cmd == kRemoveSeparator) drop_break();
    else if (cmd == kUnpin) { drop_break(); apps.erase(apps.begin() + static_cast<std::ptrdiff_t>(app)); }
    else { if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd); return; }
    if (!s.isolatedTest) s.appPrefs.Save();
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Toolbar picker T3c: the tools tile hovered in the open picker (-1 none),
// shown as a dashed preview pin after the pinned ones; and a toolbar pin
// being dragged while the picker is open.
namespace {
int g_toolbar_preview = -1;
// The picker's hovered pinned tile (T3d): tools page tool index, or an app path.
int g_toolbar_link_tool = -1;
std::wstring g_toolbar_link_app;
struct ToolbarPinDrag {
    bool down = false, active = false, out = false, moved = false, separator = false;
    int view = -1;
    std::vector<std::wstring> original_views;
    std::array<bool, 3> original_shown{};
    int index = -1;        // the pin's slot now (tools, then apps)
    POINT start{};
    std::vector<std::wstring> original_tools, original_apps;
    std::vector<std::wstring> original_view_left, original_view_right;
    float grab = 0.0f;     // pointer x - the pin's left edge at the press
    float left = 0.0f, dy = 0.0f;
    // The zone the drag aims at (app::kToolbarZoneLeft / ViewLeft / ViewRight)
    // and the gap in it; gap -1 = not picked yet. The dashed target is the cell
    // the pin holds after the landing was written, read back from the row.
    int zone = -1, gap = -1;
    D2D1_RECT_F slot{};
};
// The zone and the gap inside it are two index spaces: a gap is the k-th pin of
// that zone, so a gap carried into another zone points at a pin the pointer is
// nowhere near. Both writers of the zone go through here.
static void SetPinDragZone(ToolbarPinDrag& d, int zone) {
    if (d.zone == zone) return;
    d.zone = zone;
    d.gap = -1;
}
// A landing moves the pin and its zone in one write, so the caller may not have
// stored the new order yet. Returns whether either zone list changed.
static bool ApplyPinZone(AppState& s, const std::vector<std::wstring>& tools,
                         const std::wstring& id, int zone) {
    auto view_left = s.appPrefs.toolbar_view_left_tools;
    auto view_right = s.appPrefs.toolbar_view_right_tools;
    app::SetToolbarPinZone(view_left, view_right, id, zone);
    app::NormalizeToolbarZones(tools, view_left, view_right);
    if (view_left == s.appPrefs.toolbar_view_left_tools &&
        view_right == s.appPrefs.toolbar_view_right_tools) return false;
    s.appPrefs.toolbar_view_left_tools = std::move(view_left);
    s.appPrefs.toolbar_view_right_tools = std::move(view_right);
    return true;
}
ToolbarPinDrag g_pin_drag;
std::vector<std::wstring> g_toolbar_restore_tools, g_toolbar_restore_apps,
    g_toolbar_restore_view_left, g_toolbar_restore_view_right;
HWND g_toolbar_restore_owner = nullptr;
std::vector<std::wstring> g_toolbar_restore_views;
std::array<bool,3> g_toolbar_restore_shown{};

void PushToolbarPinDrag(AppState& s) {
    ui::ToolbarPinDragState state;
    if (g_pin_drag.active) {
        state.view = g_pin_drag.view;
        state.index = g_pin_drag.separator ? -1 : g_pin_drag.index;
        state.left = g_pin_drag.left;
        state.dy = g_pin_drag.dy;
        state.out = g_pin_drag.out;
        state.slot = g_pin_drag.slot;
        state.zone = g_pin_drag.zone;
        state.gap = g_pin_drag.gap;
    }
    if (g_toolbar_preview >= 0) state.preview_command = ToolbarToolCommand(static_cast<size_t>(g_toolbar_preview));
    // The linked pin's slot, worked out now: the toolbar order may have moved.
    if (g_toolbar_link_tool >= 0 && static_cast<size_t>(g_toolbar_link_tool) < app::kToolbarToolCount) {
        int slot = 0;
        for (const auto& id : s.appPrefs.toolbar_tools) {
            if (!app::IsToolbarTool(id)) continue;
            if (id == app::kToolbarToolIds[g_toolbar_link_tool]) { state.linked = slot; break; }
            ++slot;
        }
    } else if (!g_toolbar_link_app.empty()) {
        const auto& apps = s.appPrefs.toolbar_apps;
        for (size_t j = 0; j < apps.size() && j < app::kMaxToolbarApps; ++j)
            if (_wcsicmp(apps[j].c_str(), g_toolbar_link_app.c_str()) == 0) {
                state.linked = static_cast<int>(ToolbarPinActions(s).size() + j);
                break;
            }
    }
    ui::SetToolbarPinDrag(&s.renderer, state);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}
}

int ToolbarPreviewToolIndex() { return g_toolbar_preview; }

std::vector<ui::SelectionChipAction> ToolbarPinActions(AppState& s) {
    std::vector<ui::SelectionChipAction> out;
    const app::Tab* tab = ActiveTab(s);
    if ((s.appPrefs.toolbar_tools.empty() && g_toolbar_preview < 0 && (!tab || tab->git_root.empty())) || !tab) return out;
    const bool has_selection = tab->SelectedCount() > 0;
    const bool renaming = s.renameIndex >= 0 && s.hwndRenameEdit && IsWindowVisible(s.hwndRenameEdit);
    DWORD rename_from = 0, rename_to = 0;
    if (renaming) {
        SendMessageW(s.hwndRenameEdit, EM_GETSEL,
                     reinterpret_cast<WPARAM>(&rename_from), reinterpret_cast<LPARAM>(&rename_to));
    }
    const bool rename_has_sel = renaming && rename_from != rename_to;
    const bool rename_can_paste = renaming && IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE;
    app::SelectionCaps caps{};
    bool caps_known = false;
    std::vector<std::wstring> ids = s.appPrefs.toolbar_tools;
    if (g_toolbar_preview >= 0 && static_cast<size_t>(g_toolbar_preview) < app::kToolbarToolCount &&
        !ToolbarToolPinned(s, app::kToolbarToolIds[g_toolbar_preview]))
        ids.emplace_back(app::kToolbarToolIds[g_toolbar_preview]);
    const auto native_pins = extensions::native::PinnedCommandRows(s);
    size_t native_pin = 0;
    for (const auto& id : ids) {
        if (app::IsNativeToolbarTool(id)) {
            if (out.size() < static_cast<size_t>(ui::kToolbarCommandPins)) {
                ui::SelectionChipAction action;
                if (native_pin >= native_pins.size() || native_pins[native_pin].tooltip != id) {
                    // Keep the saved slot for drag, separators and following app pins.
                    action.enabled = action.visible = false;
                    out.push_back(std::move(action));
                    continue;
                }
                const auto& row = native_pins[native_pin++];
                action.command = row.command;
                action.glyph = !row.glyph.empty() ? row.glyph
                    : row.custom_icon != 0 ? (L"icon:#" + std::to_wstring(row.custom_icon))
                    : row.vector_icon != ui::StoreIcon::None ? (L"icon:#" + std::to_wstring(ui::StoreIconToId(row.vector_icon)))
                    : std::wstring{};
                action.label = row.text; action.enabled = row.enabled;
                out.push_back(std::move(action));
            }
            continue;
        }
        const int tool = app::ToolbarToolIndex(id);
        if (tool < 0 || out.size() >= static_cast<size_t>(ui::kToolbarCommandPins)) continue;
        const ToolbarToolDef& def = kToolbarTools[tool];
        ui::SelectionChipAction action;
        action.command = ToolbarToolCommand(static_cast<size_t>(tool));
        action.glyph = def.glyph;
        action.label = l10n::Get(def.label);
        if (const auto key = app::ShownShortcut(def.shortcut); !key.empty()) action.label += L" (" + key + L")";
        if (def.toggle) {
            action.checked = ToolbarToggleOn(s, static_cast<size_t>(tool));
            out.push_back(std::move(action));
            continue;
        }
        // Actions (not switches) can show their name beside the icon (SetToolbarPinNames).
        action.name = WithoutEllipsis(std::wstring(l10n::Get(def.label)));
        switch (def.command) {
        case app::CmdNewTextFile: case app::CmdNewMarkdownFile: action.enabled = CanCreateHere(tab); break;
        case app::CmdCopyPath: action.enabled = has_selection || !tab->current_path.empty(); break;
        case app::CmdOpenTerminal: action.enabled = !TerminalTarget(s).empty(); break;
        case app::CmdProperties: action.enabled = has_selection; break;
        case app::CmdCompressZip: action.enabled = CanCompressSelection(s); break;
        case app::CmdGroupIntoFolder: action.enabled = CanGroupSelection(tab); break;
        case app::CmdDissolveFolder: action.enabled = CanDissolveSelection(tab); break;
        case app::CmdUndo: action.enabled = s.ops.CanUndo(); break;
        // Same rules as the former fixed buttons: what is selected decides
        // (a drive takes a rename only); paste needs files or a tray batch
        // and a folder that takes them. Worked out once, when asked for.
        case app::CmdCut: case app::CmdCopy: case app::CmdRename: case app::CmdDelete: {
            if (renaming && (def.command == app::CmdCut || def.command == app::CmdCopy)) {
                action.enabled = rename_has_sel;
                break;
            }
            if (!caps_known) { caps = SelectionCapsOf(s); caps_known = true; }
            action.enabled = def.command == app::CmdCut ? caps.cut : def.command == app::CmdCopy ? caps.copy
                           : def.command == app::CmdRename ? caps.rename : caps.del;
            break;
        }
        case app::CmdPaste:
            action.enabled = renaming ? rename_can_paste
                : (CanCreateHere(tab) ? (!s.tray.batches().empty() || ClipboardHasFiles())
                                      : CanPasteHere(tab) && ClipboardHasFiles());
            break;
        case app::CmdSelectAll: case app::CmdInvertSelection: case app::CmdSelectWildcard:
            action.enabled = tab->snapshot && tab->EntryCount() > 0;
            break;
        case 0:   // split: lit while the window is split
            action.checked = LiveLayout(s).VisiblePanes().size() > 1;
            break;
        default: break;
        }
        out.push_back(std::move(action));
    }
    // Inside a repository: the Git group (Source Control, pull, push), after
    // the user's tools like the preview pin (not dragged, not saved).
    AppendGitToolbarPins(s, *tab, out, static_cast<size_t>(ui::kToolbarCommandPins));
    return out;
}

void RunToolbarAction(AppState& s, bool pin, int index) {
    if (!pin) {
        RunToolbarSelectionAction(s, index);
        return;
    }
    const auto pins = ToolbarPinActions(s);
    if (index >= static_cast<int>(pins.size())) {   // pinned apps follow the commands
        RunToolbarApp(s, static_cast<size_t>(index - static_cast<int>(pins.size())));
        return;
    }
    if (index < 0) return;
    const ui::SelectionChipAction& action = pins[static_cast<size_t>(index)];
    if (action.enabled) DispatchMenuCommand(s, action.command);
}

bool ToolbarNewCreatesFolder(const AppState& s) {
    return !(s.appPrefs.toolbar_new_primary == 1 && s.appPrefs.toolbar_last_new == 1);
}

// Screen rect of the fixed 自定义 button (the picker hangs from it).
static RECT ToolbarMoreScreenRect(AppState& s) {
    const float width = static_cast<float>(s.compositor.Width());
    const auto layout = s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                                   s.pane ? s.pane->filter_expand : 0.0f);
    const D2D1_RECT_F target = layout.overflow;
    POINT a{static_cast<LONG>(target.left), static_cast<LONG>(target.top)};
    POINT b{static_cast<LONG>(target.right), static_cast<LONG>(target.bottom)};
    if (target.right <= target.left) {
        const auto bar = s.renderer.ToolbarRect(width);
        a = {static_cast<LONG>(bar.right - 40 * s.scale), static_cast<LONG>(bar.top)};
        b = {static_cast<LONG>(bar.right - 8 * s.scale), static_cast<LONG>(bar.bottom)};
    }
    ClientToScreen(s.hwnd, &a);
    ClientToScreen(s.hwnd, &b);
    return RECT{a.x, a.y, b.x, b.y};
}

// 自定义工具栏 → 排序与筛选: the toolbar's view buttons (not pins; they
// have their own visibility and order preferences).
struct ToolbarViewDef {
    std::wstring_view id;
    const wchar_t* glyph;
    l10n::StringId label;
};
static constexpr ToolbarViewDef kToolbarViews[] = {
    {L"sort", L"\xE8CB", l10n::StringId::ToolbarSort},
    {L"filter", L"\xE71C", l10n::StringId::ToolbarFilter},
    {L"group", L"\xF168", l10n::StringId::ToolbarGroup},
    {L"fav_bar", L"\xE728", l10n::StringId::FavoritesBar},   // 收藏栏, on the 窗格 section
};
static constexpr size_t kToolbarViewCount = std::size(kToolbarViews);
static bool& ToolbarViewPref(AppState& s, size_t i) {
    return i == 0 ? s.appPrefs.toolbar_show_sort : i == 1 ? s.appPrefs.toolbar_show_filter
         : i == 2 ? s.appPrefs.toolbar_show_group : s.appPrefs.favorites_bar;
}
static bool ToolbarViewShown(const AppState& s, size_t i) {
    return i == 0 ? s.appPrefs.toolbar_show_sort : i == 1 ? s.appPrefs.toolbar_show_filter
         : i == 2 ? s.appPrefs.toolbar_show_group : s.appPrefs.favorites_bar;
}

// Section of each toolbar_tools.h id on the picker's tools page.
// Sections follow the v3 prototype: 文件 / 选择 / 显示 / 窗格 / 更多.
static int ToolbarToolSection(std::wstring_view id) {
    for (std::wstring_view file : {L"new_text", L"copy_path", L"properties", L"undo", L"cut", L"copy",
                                   L"paste", L"rename", L"delete", L"new_md", L"zip", L"group_folder", L"dissolve_folder"})
        if (id == file) return 0;
    if (id == L"select_all" || id == L"invert" || id == L"select_wild") return 1;
    for (std::wstring_view pane : {L"sidebar", L"split", L"details", L"columns", L"apply_all", L"recent"})
        if (id == pane) return 3;
    for (std::wstring_view more : {L"terminal", L"search_all", L"adv_search", L"recycle", L"map_drive",
                                   L"shortcuts", L"settings"})
        if (id == more) return 4;
    return 2;   // the display switches
}

// The tools page order: pinned tools in toolbar order lead; the rest follow
// in the prototype's catalog order.
static std::vector<size_t> ToolbarPinsOrder(const AppState& s) {
    static constexpr std::wstring_view kCatalogOrder[] = {
        L"cut", L"copy", L"paste", L"rename", L"delete", L"undo", L"new_text", L"new_md", L"copy_path",
        L"properties", L"zip", L"group_folder", L"dissolve_folder", L"select_all", L"invert", L"select_wild", L"hidden", L"protected", L"extensions", L"folder_size", L"compact",
        L"zebra", L"size_bar", L"smart_date", L"outline", L"theme", L"split", L"details", L"columns",
        L"sidebar", L"apply_all", L"recent", L"terminal", L"search_all", L"adv_search", L"recycle",
        L"map_drive", L"shortcuts", L"settings"};
    static_assert(std::size(kCatalogOrder) == app::kToolbarToolCount, "every tool has a place");
    std::vector<size_t> order;
    std::vector<char> placed(app::kToolbarToolCount, 0);
    for (const auto& id : s.appPrefs.toolbar_tools) {
        const int at = app::ToolbarToolIndex(id);
        if (at >= 0 && !placed[at]) { placed[at] = 1; order.push_back(static_cast<size_t>(at)); }
    }
    for (std::wstring_view id : kCatalogOrder) {
        const int at = app::ToolbarToolIndex(id);
        if (at >= 0 && !placed[at]) { placed[at] = 1; order.push_back(static_cast<size_t>(at)); }
    }
    for (int index : app::ToolbarViewLayoutOrder(s.appPrefs.toolbar_view_order))
        order.push_back(app::kToolbarToolCount + static_cast<size_t>(index));
    order.push_back(app::kToolbarToolCount + 3); // Favorites bar is not a view control.
    return order;
}

void ShowToolbarCustomize(AppState& s, int page) {
    if (ui::ToolbarPickerOpen()) return;
    // The button's own tooltip would otherwise hang over the picker.
    s.tooltipText.clear();
    s.hoverSince = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    ui::ToolbarCustomizeSpec spec;
    spec.title = l10n::Get(l10n::StringId::CustomizeToolbar);
    spec.done_text = l10n::Get(l10n::StringId::ToolbarDone);
    spec.tools_tab = l10n::Get(l10n::StringId::ToolbarPickerToolsTab);
    spec.apps_tab = l10n::Get(l10n::StringId::ToolbarPickerAppsTab);
    spec.sel_tab = l10n::Get(l10n::StringId::ToolbarPickerSelTab);
    spec.sel_desc = l10n::Get(l10n::StringId::ToolbarPickerSelDesc);
    spec.on_toolbar_text = l10n::Get(l10n::StringId::ToolbarPickerOnToolbar);
    spec.tools_full_text = l10n::Get(l10n::StringId::ToolbarPickerToolsFull);
    spec.max_tools = app::kMaxToolbarTools + kToolbarViewCount;
    spec.keys_text = l10n::Get(l10n::StringId::KeyboardShortcuts);
    spec.keys_hint = app::ShownShortcut(L"Ctrl+/");
    spec.on_shortcuts = [&s] { DispatchMenuCommand(s, app::CmdShortcutHelp); };
    spec.tools_desc = l10n::Get(l10n::StringId::ToolbarPickerToolsDesc);
    spec.apps_desc = l10n::Get(l10n::StringId::ToolbarPickerAppsDesc);
    spec.search_hint = l10n::Get(l10n::StringId::ToolbarPickerSearch);
    spec.empty_text = l10n::Get(l10n::StringId::ToolbarPickerEmpty);
    spec.apps_full_text = l10n::Get(l10n::StringId::ToolbarPickerAppsFull);
    spec.sections = {l10n::Get(l10n::StringId::ToolbarSectionFile), l10n::Get(l10n::StringId::ToolbarSectionSelect),
                     l10n::Get(l10n::StringId::ToolbarSectionShow), l10n::Get(l10n::StringId::ToolbarSectionPane),
                     l10n::Get(l10n::StringId::ToolbarSectionMore), l10n::Get(l10n::StringId::ToolbarSectionView)};
    for (size_t i = 0; i < std::size(kToolbarTools); ++i) {
        ui::ToolbarPickerTile tile;
        tile.glyph = kToolbarTools[i].glyph;
        tile.label = l10n::Get(kToolbarTools[i].label);
        tile.keywords = std::wstring(app::kToolbarToolIds[i]) + L" " + app::ShownShortcut(kToolbarTools[i].shortcut);
        tile.section = ToolbarToolSection(app::kToolbarToolIds[i]);
        tile.checked = ToolbarToolPinned(s, app::kToolbarToolIds[i]);
        tile.toggle = kToolbarTools[i].toggle;
        tile.toggle_on = tile.toggle && ToolbarToggleOn(s, i);
        spec.pins.push_back(std::move(tile));
    }
    // 排序与筛选: the view buttons at the toolbar's right, shown or hidden
    // in their saved order (tiles kToolbarToolCount + i).
    for (size_t i = 0; i < kToolbarViewCount; ++i) {
        ui::ToolbarPickerTile tile;
        tile.glyph = kToolbarViews[i].glyph;
        tile.label = l10n::Get(kToolbarViews[i].label);
        tile.keywords = std::wstring(kToolbarViews[i].id);
        if (kToolbarViews[i].id == L"fav_bar") tile.keywords += L" " + app::ShownShortcut(L"Ctrl+Shift+B");
        tile.section = kToolbarViews[i].id == L"fav_bar" ? 3 : 5;
        tile.checked = ToolbarViewShown(s, i);
        spec.pins.push_back(std::move(tile));
    }
    spec.pins_order = ToolbarPinsOrder(s);

    // 选中时: the chip's actions, kept ones in chip order first.
    std::vector<bool> kept(app::kSelectionActionCount, false);
    for (const auto& id : s.appPrefs.toolbar_selection) {
        const int at = app::SelectionActionIndex(id);
        if (at < 0) continue;
        kept[static_cast<size_t>(at)] = true;
        spec.selection_order.push_back(static_cast<size_t>(at));
    }
    for (size_t i = 0; i < std::size(kSelectionActions); ++i) {
        const SelectionActionDef& def = kSelectionActions[i];
        ui::ToolbarPickerTile tile;
        tile.glyph = def.glyph;
        tile.label = WithoutEllipsis(l10n::Get(def.label));
        tile.keywords = std::wstring(app::kSelectionActionIds[i]);
        switch (def.hint) {
        case kSelHintMulti: tile.badge = l10n::Get(l10n::StringId::ToolbarSelHintMulti); break;
        case kSelHintTwoFolders: tile.badge = l10n::Get(l10n::StringId::ToolbarSelHintTwoFolders); break;
        case kSelHintFolders: tile.badge = l10n::Get(l10n::StringId::ToolbarSelHintFolders); break;
        case kSelHintSearch: tile.badge = l10n::Get(l10n::StringId::ToolbarSelHintSearch); break;
        default: break;
        }
        tile.tool = def.tool ? app::ToolbarToolIndex(def.tool) : -1;
        tile.checked = kept[i];
        // Pinning moved to the chip's 固定到… menu: older prefs keep their
        // pin tiles, nobody is offered new ones.
        const std::wstring_view id = app::kSelectionActionIds[i];
        tile.hidden = !kept[i] && (id == L"quick_access" || id == L"pin_workspace" || id == L"pin_network");
        spec.selection.push_back(std::move(tile));
        if (!kept[i]) spec.selection_order.push_back(i);
    }
    spec.apps_pinned = s.appPrefs.toolbar_apps.size();
    spec.load_apps = [&s](ui::ToolbarCustomizeSpec& later) {
        FillToolbarAppRows(s, later);
    };
    spec.page = page;
    spec.anchor = ToolbarMoreScreenRect(s);
    const auto save = [&s] {
        if (!s.isolatedTest) s.appPrefs.Save();
        InvalidateRect(s.hwnd, nullptr, FALSE);
    };
    // The picker hands over the checked tiles in its order: the toolbar's.
    spec.on_tools = [&s, save](const std::vector<size_t>& pinned) {
        std::vector<std::wstring> tools;
        std::vector<std::wstring> view_order;
        bool view[kToolbarViewCount] = {};
        for (size_t index : pinned) {
            if (index < app::kToolbarToolCount) tools.emplace_back(app::kToolbarToolIds[index]);
            else if (index - app::kToolbarToolCount < kToolbarViewCount) {
                const size_t at = index - app::kToolbarToolCount;
                view[at] = true;
                if (at < app::kToolbarViewIds.size()) view_order.emplace_back(app::kToolbarViewIds[at]);
            }
        }
        bool changed = false;
        // Visibility changes do not move the hidden controls' saved slots.
        view_order = app::ReorderVisibleToolbarViews(s.appPrefs.toolbar_view_order, view_order);
        if (view_order != s.appPrefs.toolbar_view_order) {
            s.appPrefs.toolbar_view_order = std::move(view_order);
            changed = true;
        }
        for (size_t i = 0; i < kToolbarViewCount; ++i)
            if (ToolbarViewShown(s, i) != view[i]) { ToolbarViewPref(s, i) = view[i]; changed = true; }
        size_t saved_slot = 0;
        for (const auto& id : s.appPrefs.toolbar_tools) {
            if (!app::IsToolbarTool(id)) continue;
            if (app::IsNativeToolbarTool(id))
                tools.insert(tools.begin() + static_cast<std::ptrdiff_t>(std::min(saved_slot, tools.size())), id);
            ++saved_slot;
        }
        tools = app::KeepToolbarSeparators(s.appPrefs.toolbar_tools, tools);
        if (tools != s.appPrefs.toolbar_tools) {
            s.appPrefs.toolbar_tools = std::move(tools);
            if (g_toolbar_link_tool >= 0) PushToolbarPinDrag(s);   // the ring follows its pin
            changed = true;
        }
        if (changed) save();
    };
    spec.on_selection = [&s, save](const std::vector<size_t>& shown) {
        std::vector<std::wstring> actions;
        for (size_t index : shown)
            if (index < app::kSelectionActionCount) actions.emplace_back(app::kSelectionActionIds[index]);
        if (actions == s.appPrefs.toolbar_selection) return;
        s.appPrefs.toolbar_selection = std::move(actions);
        save();
    };
    spec.selection_cap = std::clamp(s.appPrefs.selection_chip_cap, app::kSelectionChipCapMin, app::kSelectionChipCapMax);
    spec.selection_cap_min = app::kSelectionChipCapMin;
    spec.selection_cap_max = app::kSelectionChipCapMax;
    spec.cap_text = l10n::Get(l10n::StringId::SelChipCapLabel);
    spec.cap_hint = l10n::Get(l10n::StringId::SelChipCapHint);
    spec.fold_text = l10n::Get(l10n::StringId::SelChipFoldNote);
    spec.on_selection_cap = [&s, save](int cap) {
        if (cap == s.appPrefs.selection_chip_cap) return;
        s.appPrefs.selection_chip_cap = cap;
        save();
    };
    spec.on_switch = [&s](size_t index) {
        FlipToolbarTool(s, index);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return ToolbarToggleOn(s, index);
    };
    spec.on_apps = [&s, save](const std::vector<ui::ToolbarPickerTile>& apps) {
        if (ApplyToolbarAppRows(s, apps)) {
            save();
            if (!g_toolbar_link_app.empty()) PushToolbarPinDrag(s);
        }
    };
    // T3c: the toolbar beside the open picker.
    spec.on_preview = [&s](int index) {
        // The view tiles show or hide in place: no dashed preview pin.
        g_toolbar_preview = index >= 0 && static_cast<size_t>(index) < app::kToolbarToolCount ? index : -1;
        PushToolbarPinDrag(s);
    };
    // T3d: a pinned tile hovered in the picker rings its toolbar pin (the
    // selection page's chip is not on the toolbar, so it rings nothing).
    spec.on_link = [&s](int page, int index, const std::wstring& value) {
        g_toolbar_link_tool = page == 0 && index >= 0 && static_cast<size_t>(index) < app::kToolbarToolCount ? index : -1;
        g_toolbar_link_app = page == 2 ? value : std::wstring{};
        PushToolbarPinDrag(s);
    };
    spec.keep_open = [&s](POINT screen) {
        ScreenToClient(s.hwnd, &screen);
        const ui::WindowViewModel vm = BuildVm(s, false);
        const D2D1_RECT_F rect = D2D1::RectF(0, 0, (float)s.compositor.Width(), (float)s.compositor.Height());
        return s.renderer.HitTest(vm, rect, (float)screen.x, (float)screen.y).region == ui::HitTestResult::ToolbarPin;
    };
    spec.resync = [&s](ui::ToolbarCustomizeSpec& now) {
        now.selection_cap = std::clamp(s.appPrefs.selection_chip_cap, app::kSelectionChipCapMin, app::kSelectionChipCapMax);
        now.pins_order = ToolbarPinsOrder(s);
        for (size_t i = 0; i < now.pins.size() && i < app::kToolbarToolCount; ++i) {
            now.pins[i].checked = ToolbarToolPinned(s, app::kToolbarToolIds[i]);
            now.pins[i].toggle_on = now.pins[i].toggle && ToolbarToggleOn(s, i);
        }
        for (size_t i = 0; i < kToolbarViewCount && app::kToolbarToolCount + i < now.pins.size(); ++i)
            now.pins[app::kToolbarToolCount + i].checked = ToolbarViewShown(s, i);
        now.apps_pinned = s.appPrefs.toolbar_apps.size();
        std::vector<char> placed(now.apps.size(), 0);
        for (const auto& path : s.appPrefs.toolbar_apps)
            for (size_t i = 0; i < now.apps.size(); ++i)
                if (!placed[i] && _wcsicmp(now.apps[i].value.c_str(), path.c_str()) == 0) {
                    placed[i] = 1;
                    now.apps_order.push_back(i);
                    break;
                }
        for (size_t i = 0; i < now.apps.size(); ++i) {
            now.apps[i].checked = placed[i] != 0;
            if (!placed[i]) now.apps_order.push_back(i);
        }
    };
    // Separators: tools by slot among the pinned tools, apps by path.
    spec.add_break_text = l10n::Get(l10n::StringId::ToolbarAddSeparator);
    spec.remove_break_text = l10n::Get(l10n::StringId::ToolbarRemoveSeparator);
    const auto tool_slot = [&s](size_t index) -> int {
        if (index >= app::kToolbarToolCount) return -1;
        const auto only = app::ToolbarToolsOnly(s.appPrefs.toolbar_tools);
        for (size_t k = 0; k + 1 < only.size(); ++k)
            if (only[k] == app::kToolbarToolIds[index]) return static_cast<int>(k);
        return -1;   // not pinned, or the last tool
    };
    const auto app_slot = [&s](const std::wstring& value) -> int {
        const auto& apps = s.appPrefs.toolbar_apps;
        const size_t n = std::min<size_t>(apps.size(), app::kMaxToolbarApps);
        for (size_t k = 0; k + 1 < n; ++k)
            if (_wcsicmp(apps[k].c_str(), value.c_str()) == 0) return static_cast<int>(k);
        return -1;
    };
    spec.break_state = [&s, tool_slot, app_slot](int page, size_t index, const std::wstring& value) -> int {
        if (page == 0) {
            const int slot = tool_slot(index);
            if (slot < 0 || slot + 1 >= 64) return -1;
            return (app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools) >> (slot + 1) & 1) ? 1 : 0;
        }
        if (page == 2 && app_slot(value) >= 0)
            return app::ToolbarAppBreakAfter(s.appPrefs.toolbar_app_breaks, value) ? 1 : 0;
        return -1;
    };
    spec.toggle_break = [&s, save, tool_slot, app_slot](int page, size_t index, const std::wstring& value) {
        if (page == 0) {
            const int slot = tool_slot(index);
            if (slot < 0) return;
            const bool on = !(app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools) >> (slot + 1) & 1);
            s.appPrefs.toolbar_tools = app::SetToolbarSeparatorAfter(s.appPrefs.toolbar_tools, static_cast<size_t>(slot), on);
        } else if (page == 2 && app_slot(value) >= 0) {
            auto& breaks = s.appPrefs.toolbar_app_breaks;
            if (app::ToolbarAppBreakAfter(breaks, value)) {
                breaks.erase(std::remove_if(breaks.begin(), breaks.end(), [&](const std::wstring& b) {
                    return _wcsicmp(b.c_str(), value.c_str()) == 0;
                }), breaks.end());
            } else {
                breaks.push_back(value);
            }
        } else {
            return;
        }
        save();
    };
    spec.dark_now = [&s] { return s.darkMode; };
    // The details pane's shell preview overlay is topmost and would sit on
    // top of the picker; hide it while the picker is up (kept loaded).
    struct CoverPreview {
        AppState& s;
        explicit CoverPreview(AppState& state) : s(state) { s.detailsPreview.SetHandlerCovered(true); }
        ~CoverPreview() { s.detailsPreview.SetHandlerCovered(false); }
    } cover{s};
    ui::ShowToolbarPicker(s.hwnd, spec, s.darkMode, s.accentColor);
    g_toolbar_preview = -1;
    g_toolbar_link_tool = -1;
    g_toolbar_link_app.clear();
    PushToolbarPinDrag(s);
}

// ---- T3c: dragging a toolbar pin while the picker is open -------------------
// Along the row it reorders (tools among tools, apps among apps; the others
// slide out of the way); let go more than 34 DIP below the row it leaves the
// toolbar. A press without a drag is a click. Either way the picker then
// rereads the toolbar and takes the activation back.
static ui::ToolbarLayout CurrentToolbarLayout(AppState& s) {
    const float width = static_cast<float>(s.compositor.Width());
    return s.renderer.ToolbarLayoutAt(width, s.renderer.NewButtonWidthPx(s.renderer.ToolbarCompact(width)),
                                      s.pane ? s.pane->filter_expand : 0.0f);
}

bool ToolbarPinDragging() { return g_pin_drag.down; }

void BeginToolbarPinDrag(AppState& s, int index, POINT pt) {
    const auto layout = CurrentToolbarLayout(s);
    if (index < 0 || index >= static_cast<int>(layout.pins.size())) return;
    g_pin_drag = ToolbarPinDrag{};
    g_pin_drag.down = true;
    g_pin_drag.index = index;
    g_pin_drag.start = pt;
    g_pin_drag.original_tools = s.appPrefs.toolbar_tools;
    g_pin_drag.original_apps = s.appPrefs.toolbar_apps;
    g_pin_drag.original_view_left = s.appPrefs.toolbar_view_left_tools;
    g_pin_drag.original_view_right = s.appPrefs.toolbar_view_right_tools;
    g_pin_drag.original_views = s.appPrefs.toolbar_view_order;
    g_pin_drag.original_shown = {s.appPrefs.toolbar_show_sort,s.appPrefs.toolbar_show_filter,s.appPrefs.toolbar_show_group};
    g_pin_drag.grab = static_cast<float>(pt.x) - layout.pins[static_cast<size_t>(index)].left;
    SetCapture(s.hwnd);
}

void BeginToolbarViewDrag(AppState& s, int view, POINT pt) {
    BeginToolbarPinDrag(s, 0, pt);
    g_pin_drag.view = view;
    g_pin_drag.index = -1;
    const auto layout=CurrentToolbarLayout(s);
    const D2D1_RECT_F views[]{layout.sort,layout.filter,layout.group};
    if(view>=0 && view<3)g_pin_drag.grab=static_cast<float>(pt.x)-views[view].left;
}

bool BeginToolbarSeparatorDrag(AppState& s, POINT pt) {
    const auto layout = CurrentToolbarLayout(s);
    for (size_t i = 1; i < layout.pins.size() && i < 64; ++i) {
        const auto& r = layout.pins[i];
        if (!(layout.pin_dividers >> i & 1) || r.right <= r.left) continue;
        if (std::fabs(static_cast<float>(pt.x) - (r.left - 6.0f * s.scale)) <= 5.0f * s.scale &&
            pt.y >= r.top && pt.y <= r.bottom) {
            BeginToolbarPinDrag(s, static_cast<int>(i), pt);
            g_pin_drag.separator = true;
            return true;
        }
    }
    return false;
}

void BeginToolbarMenuDrag(AppState& s, int tool, POINT screen) {
    if (tool >= 1000 && tool < 1003) {
        ScreenToClient(s.hwnd,&screen);
        BeginToolbarViewDrag(s,tool-1000,screen);
        bool* shown[]{&s.appPrefs.toolbar_show_sort,&s.appPrefs.toolbar_show_filter,&s.appPrefs.toolbar_show_group};
        *shown[tool-1000]=true;
        g_pin_drag.active=true;g_pin_drag.moved=true;
        return;
    }
    if (tool < 0 || static_cast<size_t>(tool) >= app::kToolbarToolCount) return;
    const auto original = s.appPrefs.toolbar_tools;
    const std::wstring id(app::kToolbarToolIds[tool]);
    auto only = app::ToolbarToolsOnly(original);
    auto found = std::find(only.begin(), only.end(), id);
    if (found == only.end()) {
        s.appPrefs.toolbar_tools.push_back(id);
        only.push_back(id);
        found = only.end() - 1;
    }
    InvalidateRect(s.hwnd,nullptr,FALSE);
    UpdateWindow(s.hwnd); // synchronize renderer pin count/layout before capturing the new pin
    ScreenToClient(s.hwnd, &screen);
    BeginToolbarPinDrag(s, static_cast<int>(found - only.begin()), screen);
    g_pin_drag.original_tools = original;
    g_pin_drag.active = true;
    g_pin_drag.moved = s.appPrefs.toolbar_tools != original;
    g_pin_drag.grab = 16.0f * s.scale;
    MoveToolbarPinDrag(s, screen);
}

void MoveToolbarPinDrag(AppState& s, POINT pt) {
    ToolbarPinDrag& d = g_pin_drag;
    if (!d.down) return;
    const float dx = static_cast<float>(pt.x - d.start.x), dy = static_cast<float>(pt.y - d.start.y);
    if (d.view >= 0) {
        if (!d.active && std::hypot(dx,dy) < 6.0f*s.scale) return;
        d.active = true;
        const auto layout = CurrentToolbarLayout(s);
        const D2D1_RECT_F views[]{layout.sort,layout.filter,layout.group};
        const auto& more=layout.overflow;
        d.out=pt.y<more.top-30*s.scale || pt.y>more.bottom+26*s.scale ||
            (pt.x>=more.left && pt.x<=more.right);
        int target=d.view;float distance=1e9f;
        for(int i=0;i<3;++i) {
            if(views[i].right<=views[i].left)continue;
            const float delta=std::fabs(static_cast<float>(pt.x)-(views[i].left+views[i].right)*0.5f);
            if(delta<distance){distance=delta;target=i;}
        }
        const float middle=(layout.create.right+layout.overflow.left)*0.5f;
        if(!d.out) {
            int slot=-1;
            if(pt.x<middle) {
                slot=0;
                const int count=static_cast<int>(app::ToolbarToolsOnly(s.appPrefs.toolbar_tools).size());
                for(int i=0;i<count && i<ui::kToolbarPinSlots;++i) {
                    const auto& pin=layout.pins[i];
                    if(pin.right>pin.left && pt.x>(pin.left+pin.right)*0.5f)slot=i+1;
                }
            }
            const auto changed=app::SetToolbarViewSlot(s.appPrefs.toolbar_tools,d.view,slot);
            d.moved=d.moved || changed!=s.appPrefs.toolbar_tools;
            s.appPrefs.toolbar_tools=changed;
        }
        if(target!=d.view && !d.out && pt.x>=middle) {
            auto& order=s.appPrefs.toolbar_view_order;
            order=app::NormalizeToolbarViewOrder(order);
            const std::wstring id(app::kToolbarViewIds[d.view]);
            const std::wstring to(app::kToolbarViewIds[target]);
            const auto position=std::find(order.begin(),order.end(),to)-order.begin();
            order.erase(std::find(order.begin(),order.end(),id));
            order.insert(order.begin()+position,id);
            d.moved=true;
        }
        d.left=static_cast<float>(pt.x)-d.grab;
        d.dy=std::clamp(dy,-4.0f*s.scale,14.0f*s.scale);
        PushToolbarPinDrag(s);
        return;
    }
    const int tools = static_cast<int>(std::min<size_t>(app::ToolbarToolsOnly(s.appPrefs.toolbar_tools).size(),
                                                        ui::kToolbarCommandPins));
    const int pins = static_cast<int>(ToolbarPinActions(s).size());
    const int apps = static_cast<int>(std::min<size_t>(s.appPrefs.toolbar_apps.size(), app::kMaxToolbarApps));
    const bool is_tool = d.index < tools;
    const bool is_app = d.index >= pins && d.index < pins + apps;
    if (!is_tool && !is_app) return;   // the preview pin
    if (!d.active) {
        if (std::hypot(dx, dy) < 6.0f * s.scale) return;
        d.active = true;
    }
    const auto layout = CurrentToolbarLayout(s);
    D2D1_RECT_F home = layout.pins[static_cast<size_t>(d.index)];
    if (home.right <= home.left) home = layout.create;
    d.left = static_cast<float>(pt.x) - d.grab;
    // Below the row it stays in sight (14 DIP down at most), faded once
    // letting go would take it off.
    d.dy = std::clamp(dy, -4.0f * s.scale, 14.0f * s.scale);
    // The dashed target is not worked out from the pointer: the landing below is
    // written every frame, so the cell the pin holds *is* the drop it would take.
    const auto mark_own_cell = [&](const ui::ToolbarLayout& row) {
        if (d.out || d.index < 0) return;
        const auto at = static_cast<size_t>(d.index);
        if (at >= row.pins.size()) return;
        if (row.pins[at].right > row.pins[at].left) d.slot = row.pins[at];
    };
    // Two drop blocks only: right of 新建 and from the second zone's first icon
    // (see ui::MakeToolbarDropArea). The empty stretch between them and the view
    // controls take no drop, so the pin keeps the place it last had and the row
    // stops re-flowing under a pointer that is only passing through.
    const float pointer_x = static_cast<float>(pt.x);
    d.out = pt.y < home.top - 30.0f * s.scale || pt.y > home.bottom + 26.0f * s.scale;
    const auto area = ui::MakeToolbarDropArea(layout, s.scale);
    const bool in_left = ui::ToolbarDropInLeft(area, pointer_x);
    const bool in_right = ui::ToolbarDropInRight(area, pointer_x);
    if (ui::ToolbarDropNeutral(area, pointer_x) || (!in_left && !in_right)) {
        mark_own_cell(layout);
        PushToolbarPinDrag(s);
        return;
    }
    // 自定义 只在图标正中算「移出」：它右边那一格空槽是拖进区 2 的落点。
    const auto& more = layout.overflow;
    const bool on_more = layout.overflow_shown &&
        pointer_x >= more.left + 3.0f * s.scale && pointer_x <= more.right - 3.0f * s.scale &&
        pt.y >= more.top - 4.0f * s.scale && pt.y <= more.bottom + 10.0f * s.scale;
    // 视图组右侧（含 自定义 左侧那一格）是区 2，左侧是区 1。
    const int zone = in_left ? app::kToolbarZoneLeft
        : pointer_x >= area.views_right ? app::kToolbarZoneViewRight : app::kToolbarZoneViewLeft;
    SetPinDragZone(d, zone);
    const uint64_t near_mask = app::ToolbarZoneMask(s.appPrefs.toolbar_tools, s.appPrefs.toolbar_view_left_tools);
    const uint64_t far_mask = app::ToolbarZoneMask(s.appPrefs.toolbar_tools, s.appPrefs.toolbar_view_right_tools);
    const auto zone_of = [&](int slot) {
        if (near_mask >> slot & 1) return app::kToolbarZoneViewLeft;
        if (far_mask >> slot & 1) return app::kToolbarZoneViewRight;
        return app::kToolbarZoneLeft;
    };
    const int from = is_tool ? 0 : pins, to = is_tool ? tools : pins + apps;
    // The place it falls into is a *gap* of its zone, not a pin: gap k means "in
    // front of the zone's k-th pin", gap == count "after the last one". Borders
    // are pin centres, so a place the pointer picked stays picked.
    int zone_slot[ui::kToolbarPinSlots] = {};
    float zone_centre[ui::kToolbarPinSlots] = {};
    int zone_count = 0;
    for (int i = from; i < to && i < static_cast<int>(layout.pins.size()); ++i) {
        if (is_tool && zone_of(i) != d.zone) continue;
        const D2D1_RECT_F r = layout.pins[static_cast<size_t>(i)];
        if (r.right <= r.left) continue;
        zone_slot[zone_count] = i;
        zone_centre[zone_count] = (r.left + r.right) * 0.5f;
        ++zone_count;
    }
    // A 7 DIP band around a centre keeps a resting pointer from swapping two
    // pins at frame rate (both decisions live in toolbar_drag_geometry.h).
    const int gap = app::ToolbarGapWithBand(d.gap, app::ToolbarGapAt(zone_centre, zone_count, pointer_x),
                                            zone_centre, zone_count, pointer_x, 7.0f * s.scale);
    d.gap = gap;
    // The gap as a slot in toolbar_tools (tools first, then the apps): the index
    // the pin goes in front of, or the number of pins for "after the last one".
    int gap_slot = from + gap;
    if (is_tool) {
        if (zone_count > 0) gap_slot = gap < zone_count ? zone_slot[gap] : zone_slot[zone_count - 1] + 1;
        else {
            // An empty zone joins in run order: in front of the first pin of a
            // later zone, or at the end of the row when there is none.
            gap_slot = tools;
            for (int i = 0; i < tools; ++i)
                if (zone_of(i) > d.zone) { gap_slot = i; break; }
        }
    }
    if (d.separator) {
        if (gap_slot > 0 && gap_slot < tools && gap_slot != d.index) {
            auto mask = app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools);
            mask &= ~(uint64_t{1} << d.index);
            mask |= uint64_t{1} << gap_slot;
            s.appPrefs.toolbar_tools = app::KeepToolbarViewSlots(s.appPrefs.toolbar_tools,
                app::WithToolbarSeparators(app::ToolbarToolsOnly(s.appPrefs.toolbar_tools), mask));
            d.index = gap_slot;
            d.moved = true;
        }
        mark_own_cell(CurrentToolbarLayout(s));
        PushToolbarPinDrag(s);
        return;
    }
    if (on_more) {
        // Let go here and it comes off the toolbar (EndToolbarPinDrag does it).
        // The red target is 自定义 itself, not the zone's free slot.
        d.out = true;
        if (more.right > more.left) d.slot = more;
        PushToolbarPinDrag(s);
        return;
    }
    // One write for one landing: the place it takes in the order and the zone it
    // joins go in together, before the row is laid out again — two writes would
    // re-flow the row twice and move the pins by the seam backwards for a frame.
    const int landed = app::ToolbarLandingSlot(d.index, gap_slot);
    if (is_tool && d.index >= 0) {
        const auto only = app::ToolbarToolsOnly(s.appPrefs.toolbar_tools);
        const bool joins = d.index < static_cast<int>(only.size()) && zone_of(d.index) != zone;
        if ((landed != d.index || joins) && d.index < static_cast<int>(only.size())) {
            auto next_tools = landed != d.index
                ? app::MoveToolbarToolToGap(s.appPrefs.toolbar_tools, static_cast<size_t>(d.index),
                                            static_cast<size_t>(gap_slot))
                : s.appPrefs.toolbar_tools;
            const bool tools_changed = next_tools != s.appPrefs.toolbar_tools;
            const bool zone_changed = ApplyPinZone(s, app::ToolbarToolsOnly(next_tools),
                                                   only[static_cast<size_t>(d.index)], zone);
            if (tools_changed) s.appPrefs.toolbar_tools = std::move(next_tools);
            if (tools_changed || zone_changed) d.moved = true;
            d.index = landed;
        }
    } else if (landed != d.index) {
        // `landed` already carries the shift of taking the pin out.
        const int a = d.index - pins, at = landed - pins;
        if (a >= 0 && at >= 0 && a < static_cast<int>(s.appPrefs.toolbar_apps.size()) &&
            at <= static_cast<int>(s.appPrefs.toolbar_apps.size())) {
            std::wstring item = std::move(s.appPrefs.toolbar_apps[static_cast<size_t>(a)]);
            s.appPrefs.toolbar_apps.erase(s.appPrefs.toolbar_apps.begin() + a);
            s.appPrefs.toolbar_apps.insert(s.appPrefs.toolbar_apps.begin() + at, std::move(item));
            d.index = pins + at;
            d.moved = true;
        }
    }
    mark_own_cell(CurrentToolbarLayout(s));
    PushToolbarPinDrag(s);
}

void EndToolbarPinDrag(AppState& s, bool cancel) {
    ToolbarPinDrag d = g_pin_drag;
    if (!d.down) return;
    g_pin_drag = ToolbarPinDrag{};
    if (GetCapture() == s.hwnd) ReleaseCapture();
    if (cancel) {
        s.appPrefs.toolbar_tools = d.original_tools;
        s.appPrefs.toolbar_apps = d.original_apps;
        s.appPrefs.toolbar_view_left_tools = d.original_view_left;
        s.appPrefs.toolbar_view_right_tools = d.original_view_right;
        s.appPrefs.toolbar_view_order = d.original_views;
        s.appPrefs.toolbar_show_sort=d.original_shown[0];
        s.appPrefs.toolbar_show_filter=d.original_shown[1];
        s.appPrefs.toolbar_show_group=d.original_shown[2];
    }
    bool changed = d.moved && !cancel;
    if (d.active && d.out && !cancel && d.view >= 0) {
        bool* shown[]{&s.appPrefs.toolbar_show_sort,&s.appPrefs.toolbar_show_filter,&s.appPrefs.toolbar_show_group};
        *shown[d.view]=false;changed=true;
    }
    if (d.active && d.out && !cancel && d.view < 0) {
        const int tools = static_cast<int>(std::min<size_t>(app::ToolbarToolsOnly(s.appPrefs.toolbar_tools).size(),
                                                            ui::kToolbarCommandPins));
        const int pins = static_cast<int>(ToolbarPinActions(s).size());
        if (d.separator) {
            const auto mask = app::ToolbarSeparatorMask(s.appPrefs.toolbar_tools) & ~(uint64_t{1} << d.index);
            s.appPrefs.toolbar_tools = app::KeepToolbarViewSlots(s.appPrefs.toolbar_tools,
                app::SetToolbarRightFrom(app::WithToolbarSeparators(app::ToolbarToolsOnly(s.appPrefs.toolbar_tools), mask),
                    app::ToolbarRightFrom(s.appPrefs.toolbar_tools)));
            changed = true;
        } else if (d.index < tools) {
            auto removed = app::RemoveToolbarTool(s.appPrefs.toolbar_tools, static_cast<size_t>(d.index));
            NoteUnpinned(s, s.appPrefs.toolbar_tools, removed);
            s.appPrefs.toolbar_tools = std::move(removed);
            changed = true;
        } else if (d.index >= pins && d.index - pins < static_cast<int>(s.appPrefs.toolbar_apps.size())) {
            s.appPrefs.toolbar_apps.erase(s.appPrefs.toolbar_apps.begin() + (d.index - pins));
            changed = true;
        }
        // A removed tool leaves its zone list behind it.
        app::NormalizeToolbarZones(s.appPrefs.toolbar_tools, s.appPrefs.toolbar_view_left_tools,
                                   s.appPrefs.toolbar_view_right_tools);
    }
    if (changed) {
        g_toolbar_restore_tools = d.original_tools;
        g_toolbar_restore_apps = d.original_apps;
        g_toolbar_restore_view_left = d.original_view_left;
        g_toolbar_restore_view_right = d.original_view_right;
        g_toolbar_restore_owner = s.hwnd;
        g_toolbar_restore_views=d.original_views;
        g_toolbar_restore_shown=d.original_shown;
        if (!s.isolatedTest) s.appPrefs.Save();
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo,
            l10n::Get(l10n::StringId::ToolbarDragChanged), {},
            {{l10n::Get(l10n::StringId::ToolbarDragRestore), WM_COMMAND, 35004}});
    }
    PushToolbarPinDrag(s);
    if (!d.active && !cancel && d.view >= 0) {
        if(d.view==0) ShowSortDropdown(s);
        else if(d.view==1) ShowFilterEditor(s);
        else ShowGroupDropdown(s);
    }
    if (!d.active && !cancel && !d.separator && d.view < 0) RunToolbarAction(s, true, d.index);   // a click
    ui::ToolbarPickerActivate();
}

void RestoreToolbarDrag(AppState& s) {
    if (g_toolbar_restore_owner != s.hwnd) return;
    s.appPrefs.toolbar_tools = std::move(g_toolbar_restore_tools);
    s.appPrefs.toolbar_apps = std::move(g_toolbar_restore_apps);
    s.appPrefs.toolbar_view_left_tools = std::move(g_toolbar_restore_view_left);
    s.appPrefs.toolbar_view_right_tools = std::move(g_toolbar_restore_view_right);
    g_toolbar_restore_owner = nullptr;
    s.appPrefs.toolbar_view_order=std::move(g_toolbar_restore_views);
    s.appPrefs.toolbar_show_sort=g_toolbar_restore_shown[0];
    s.appPrefs.toolbar_show_filter=g_toolbar_restore_shown[1];
    s.appPrefs.toolbar_show_group=g_toolbar_restore_shown[2];
    if (!s.isolatedTest) s.appPrefs.Save();
    PushToolbarPinDrag(s);
}

// Toolbar toggle tools: the same change and effects as the settings page.
static void FlipToolbarTool(AppState& s, size_t index) {
    if (index >= app::kToolbarToolCount || !kToolbarTools[index].toggle) return;
    const std::wstring_view id = app::kToolbarToolIds[index];
    if (id == L"sidebar") { ToggleSidebarCollapsed(s); return; }
    if (id == L"theme") { ToggleTheme(s); return; }
    if (id == L"details" || id == L"columns" || id == L"folder_size") { DispatchMenuCommand(s, kToolbarTools[index].command); return; }
    app::AppPrefs& p = s.appPrefs;
    app::SettingsEffect effect = app::SettingsEffect::ListStyle;
    if (id == L"hidden") { p.show_hidden_files = !p.show_hidden_files; effect = app::SettingsEffect::FileVisibility; }
    else if (id == L"protected") { p.show_protected_os_files = !p.show_protected_os_files; effect = app::SettingsEffect::FileVisibility; }
    else if (id == L"compact") { p.row_height = p.row_height <= 28 ? 34 : 28; effect = app::SettingsEffect::RowHeight; }
    else if (id == L"zebra") p.list_zebra_rows = !p.list_zebra_rows;
    else if (id == L"size_bar") p.list_size_bar = !p.list_size_bar;
    else if (id == L"smart_date") p.list_smart_date = !p.list_smart_date;
    else if (id == L"outline") p.list_selection_outline = !p.list_selection_outline;
    else if (id == L"extensions") p.show_file_extensions = !p.show_file_extensions;
    else return;
    if (!s.isolatedTest) p.Save();
    ApplySettingsEffects(s, effect);
}

void ShowAdvancedSearch(AppState& s, bool require_scope) {
    if (!s.appPrefs.search_enabled) return;
    app::Tab* tab = ActiveTab(s);
    std::wstring current;
    if (tab && !tab->current_path.empty() && !fs::IsVirtualPath(tab->current_path))
        current = path::StripExtendedPathPrefix(tab->current_path);
    std::wstring rest;
    if (tab) {
        std::wstring kind;
        app::ParsePulsePath(tab->current_path, &kind, &rest);
        if (kind != L"search") rest.clear();
    }
    app::AdvancedSearchSpec spec = app::ParseSearchQuery(rest, current);
    if (s.addressSearching && IsWindow(s.hwndAddressEdit)) {
        std::wstring draft(static_cast<size_t>(GetWindowTextLengthW(s.hwndAddressEdit)) + 1, L'\0');
        draft.resize(GetWindowTextW(s.hwndAddressEdit, draft.data(), static_cast<int>(draft.size())));
        if (s.addressSearchContent) {
            spec.content = draft;
            spec.current_folder = s.addressSearchRoot;
            spec.custom_folder.clear();
            spec.location = s.addressSearchCurrent && !spec.current_folder.empty()
                ? app::LocationScope::CurrentFolder : app::LocationScope::Indexed;
        } else {
            spec = app::ParseSearchQuery(app::CompileNameQueryInput(draft,
                s.addressSearchCurrent ? s.addressSearchRoot : L""), current);
        }
    }
    if (spec.location == app::LocationScope::Indexed && !current.empty() &&
        (require_scope || (rest.empty() && !s.addressSearching)))
        spec.location = app::LocationScope::CurrentFolder;
    // Live "about N results" while the form is edited (filename matches only).
    auto count = [&s](HWND dialog, const std::wstring& query) {
        const auto split = app::SplitSearchQueryText(query);
        index::Query q;
        q.needle = app::ApplyContentSearchGuards(split.filename_needle, split);
        q.path_prefix = split.path_prefix;
        q.limit = 1;
        s.advancedCountHwnd = dialog;
        s.advancedCountId = ++s.nextIndexReq;
        q.session_id = s.advancedCountId;
        DispatchIndexSearch(s, q, s.advancedCountId);
    };
    const auto result = ui::ShowAdvancedSearchDialog(s.hwnd, spec, s.darkMode, s.accentColor, count, s.appPrefs.list_selection_outline);
    s.advancedCountId = 0;
    s.advancedCountHwnd = nullptr;
    if (result.accepted)
        NavigateTo(s, app::MakeSearchPath(result.query));
}

void ShowSearchFilterMenu(AppState& s, int chip, RECT control_rect) {
    if (chip >= 3) {
        ShowAdvancedSearch(s, false);
        return;
    }
    if (!EnsureMenu(s)) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab) return;
    std::wstring kind, rest;
    app::ParsePulsePath(tab->current_path, &kind, &rest);
    if (kind != L"search") return;
    app::AdvancedSearchSpec spec = app::ParseSearchQuery(rest, {});
    constexpr int kTypeCustomCmd = 9;
    std::vector<ui::FluentMenuItem> items;
    auto add = [&](int cmd, const std::wstring& text, bool checked) {
        ui::FluentMenuItem item;
        item.command = cmd;
        item.text = text;
        item.checked = checked;
        items.push_back(std::move(item));
    };
    if (chip == 0) {
        struct Row { int cmd; l10n::StringId id; index::SearchKind kind; };
        const Row rows[] = {
            {1, l10n::StringId::KindAny, index::SearchKind::Any},
            {2, l10n::StringId::KindFolder, index::SearchKind::Folder},
            {3, l10n::StringId::KindDocument, index::SearchKind::Document},
            {4, l10n::StringId::KindImage, index::SearchKind::Image},
            {5, l10n::StringId::KindVideo, index::SearchKind::Video},
            {6, l10n::StringId::KindAudio, index::SearchKind::Audio},
            {7, l10n::StringId::KindArchive, index::SearchKind::Archive},
            {8, l10n::StringId::KindCode, index::SearchKind::Code},
        };
        for (const auto& row : rows) {
            add(row.cmd, l10n::Get(row.id), spec.kind == row.kind);
        }
        add(kTypeCustomCmd, spec.custom_exts.empty()
            ? l10n::Get(l10n::StringId::KindCustom) : spec.custom_exts,
            spec.kind == index::SearchKind::Custom);
    } else {
        if (chip == 1) {
            add(1, l10n::Get(l10n::StringId::DateAny), spec.date == app::DatePreset::Any);
            add(2, l10n::Get(l10n::StringId::DateToday), spec.date == app::DatePreset::Today);
            add(3, l10n::Get(l10n::StringId::DateYesterday), spec.date == app::DatePreset::Yesterday);
            add(4, l10n::Get(l10n::StringId::DateThisWeek), spec.date == app::DatePreset::ThisWeek);
            add(5, l10n::Get(l10n::StringId::DateThisMonth), spec.date == app::DatePreset::ThisMonth);
            add(6, l10n::Get(l10n::StringId::DateThisYear), spec.date == app::DatePreset::ThisYear);
        } else {
            add(1, l10n::Get(l10n::StringId::SizeAny), spec.size == app::SizePreset::Any);
            add(2, l10n::Get(l10n::StringId::SizeEmpty), spec.size == app::SizePreset::Empty);
            add(3, l10n::Get(l10n::StringId::SizeLt1MB), spec.size == app::SizePreset::Lt1MB);
            add(4, l10n::Get(l10n::StringId::Size1To10MB), spec.size == app::SizePreset::From1To10MB);
            add(5, l10n::Get(l10n::StringId::SizeGt10MB), spec.size == app::SizePreset::Gt10MB);
            add(6, l10n::Get(l10n::StringId::SizeGt100MB), spec.size == app::SizePreset::Gt100MB);
            add(7, l10n::Get(l10n::StringId::SizeGt1GB), spec.size == app::SizePreset::Gt1GB);
        }
    }
    s.menu->SetTheme(s.darkMode, s.accentColor);
    const int cmd = s.menu->TrackDropdown(control_rect, std::move(items));
    if (chip == 0) {
        if (cmd == kTypeCustomCmd) {
            if (spec.custom_exts.empty()) {
                ShowAdvancedSearch(s, false);
                return;
            }
            spec.kind = index::SearchKind::Custom;
        } else if (cmd > 0) {
            spec.kind = static_cast<index::SearchKind>(cmd - 1);
            spec.custom_exts.clear();
        } else {
            return;
        }
    } else {
        if (cmd <= 0) return;
        if (chip == 1) spec.date = static_cast<app::DatePreset>(cmd - 1);
        else spec.size = static_cast<app::SizePreset>(cmd - 1);
    }
    NavigateTo(s, app::MakeSearchPath(app::CompileSearchQuery(spec)));
}

// Windows' own JSON file dialog (导出别名 / 导入别名, 标签库).
bool PickJsonFile(HWND owner, bool save, const wchar_t* file_name, std::wstring& out) {
    IFileDialog* dlg = nullptr;
    const HRESULT hr = save
        ? CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileSaveDialog,
                           reinterpret_cast<void**>(&dlg))
        : CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                           reinterpret_cast<void**>(&dlg));
    if (FAILED(hr) || !dlg) return false;
    const COMDLG_FILTERSPEC spec{L"JSON", L"*.json"};
    dlg->SetFileTypes(1, &spec);
    dlg->SetDefaultExtension(L"json");
    if (save && file_name) dlg->SetFileName(file_name);
    bool ok = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                out = path;
                CoTaskMemFree(path);
                ok = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return ok;
}

// 管理别名: every alias (type to filter), click opens the item, the row's ×
// removes the alias; 导出 / 导入 below.
void ShowAliasManager(AppState& s) {
    if (!EnsureMenu(s)) return;
    const auto fold = [](std::wstring t) {
        for (auto& c : t) c = static_cast<wchar_t>(std::towlower(c));
        return t;
    };
    for (int round = 0; round < 64; ++round) {
        auto all = app::AliasStore::Instance().All();
        std::sort(all.begin(), all.end(), [](const app::AliasEntry& l, const app::AliasEntry& r) {
            return lstrcmpiW(l.alias.c_str(), r.alias.c_str()) < 0;
        });
        std::vector<std::wstring> shown;
        auto build = [&](const std::wstring& query) {
            std::vector<ui::FluentMenuItem> items;
            shown.clear();
            const std::wstring q = fold(query);
            for (const auto& e : all) {
                if (shown.size() >= 30) break;
                if (!q.empty() && !app::AliasStore::AliasMatches(e.alias, q) &&
                    fold(e.path).find(q) == std::wstring::npos) continue;
                const DWORD attrs = GetFileAttributesW(e.path.c_str());
                ui::FluentMenuItem item;
                item.command = app::CmdAliasOpenBase + static_cast<int>(shown.size());
                item.trailing_command = app::CmdAliasRemoveBase + static_cast<int>(shown.size());
                item.text = e.alias;
                item.glyph = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)
                    ? L"\xE8B7" : L"\xE8A5";
                item.secondary = attrs == INVALID_FILE_ATTRIBUTES;  // the item is gone
                item.shortcut = e.path;
                item.shortcut_inline = true;
                item.tooltip = e.path;
                shown.push_back(e.path);
                items.push_back(std::move(item));
            }
            if (items.empty()) {
                ui::FluentMenuItem none;
                none.text = l10n::Get(all.empty() ? l10n::StringId::NoAliasesYet : l10n::StringId::NoMatches);
                none.enabled = false;
                items.push_back(std::move(none));
            }
            items.back().separator_after = true;
            ui::FluentMenuItem out;
            out.command = app::CmdExportAliases;
            out.text = l10n::Get(l10n::StringId::ExportAliasesEllipsis);
            out.glyph = L"\xEDE1";  // export
            out.enabled = !all.empty();
            items.push_back(std::move(out));
            ui::FluentMenuItem in;
            in.command = app::CmdImportAliases;
            in.text = l10n::Get(l10n::StringId::ImportAliasesEllipsis);
            in.glyph = L"\xE8B5";  // import
            items.push_back(std::move(in));
            return items;
        };
        D2D1_RECT_F addr = s.renderer.AddressBarRect(static_cast<float>(s.compositor.Width()));
        POINT pt{ static_cast<LONG>(std::lround(addr.left)), static_cast<LONG>(std::lround(addr.bottom)) };
        ClientToScreen(s.hwnd, &pt);
        s.menu->SetFilterPlaceholder(l10n::Get(l10n::StringId::FilterAliasesPlaceholder));
        const int cmd = s.menu->TrackPopup(pt, build(L""), build, false);
        s.menu->SetFilterPlaceholder({});
        if (cmd >= app::CmdAliasRemoveBase && cmd < app::CmdAliasRemoveBase + 30) {
            const size_t index = static_cast<size_t>(cmd - app::CmdAliasRemoveBase);
            if (index < shown.size()) app::AliasStore::Instance().Set(shown[index], L"");
            InvalidateRect(s.hwnd, nullptr, FALSE);
            if (app::AliasStore::Instance().Empty()) return;
            continue;
        }
        if (cmd >= app::CmdAliasOpenBase && cmd < app::CmdAliasOpenBase + 30) {
            const size_t index = static_cast<size_t>(cmd - app::CmdAliasOpenBase);
            if (index >= shown.size()) return;
            const std::wstring& path = shown[index];
            const DWORD attrs = GetFileAttributesW(path.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                NavigateTo(s, path);
                return;
            }
            // A file: its folder, with it selected.
            const std::wstring parent = fs::ParentPath(path);
            if (parent.empty()) return;
            const size_t slash = path.find_last_of(L"\\/");
            NavigateTo(s, parent);
            if (app::Tab* tab = ActiveTab(s)) {
                const std::wstring leaf = slash == std::wstring::npos ? path : path.substr(slash + 1);
                tab->pending_selected_names = {leaf};
                tab->pending_selection_revision = tab->selection_revision;
                tab->pending_selected_name = leaf;
                tab->pending_ensure_selection_visible = true;
            }
            return;
        }
        if (cmd == app::CmdExportAliases) {
            std::wstring file;
            if (PickJsonFile(s.hwnd, true, L"pulse-aliases.json", file) && !app::AliasStore::Instance().ExportTo(file))
                MessageBeep(MB_ICONWARNING);
            return;
        }
        if (cmd == app::CmdImportAliases) {
            std::wstring file;
            if (!PickJsonFile(s.hwnd, false, nullptr, file)) return;
            if (app::AliasStore::Instance().ImportFrom(file) < 0) {
                MessageBeep(MB_ICONWARNING);
                return;
            }
            InvalidateRect(s.hwnd, nullptr, FALSE);
            continue;  // show the list with what came in
        }
        return;
    }
}

namespace {

// The command palette's 这次用过的: actions run from it this session, newest
// first. Memory only, shared by the windows of this process.
std::vector<int>& PaletteUsed() {
    static std::vector<int> used;
    return used;
}

void RememberPaletteAction(int action) {
    if (action < 0) return;
    auto& used = PaletteUsed();
    used.erase(std::remove(used.begin(), used.end(), action), used.end());
    used.insert(used.begin(), action);
    if (used.size() > 8) used.resize(8);
}

} // namespace

void ShowOmnibar(AppState& s, OmnibarMode mode) {
    // Editing a path is navigation, not a palette search with an empty-result row.
    if (mode == OmnibarMode::Path) {
        ShowAddressEditor(s);
        return;
    }
    if (!EnsureMenu(s)) return;
    if (s.addressEditing) HideAddressEditor(s, false);
    if (s.renameIndex >= 0) HideRenameOverlay(s, false);
    if (!s.tagRenameId.empty()) HideTagRenameOverlay(s, true);
    if (s.filterEditing) HideFilterEditor(s, true);

    std::wstring prefill;
    bool select_all = true;
    bool hover_first = true;
    if (mode == OmnibarMode::Command) {
        prefill = L">";
        select_all = false;
    }

    s.addressEditing = true;
    InvalidateRect(s.hwnd, nullptr, FALSE);

    D2D1_RECT_F addr = s.renderer.AddressBarRect(static_cast<float>(s.compositor.Width()));
    POINT tl{ static_cast<LONG>(std::lround(addr.left)),
              static_cast<LONG>(std::lround(addr.top)) };
    POINT br{ static_cast<LONG>(std::lround(addr.right)),
              static_cast<LONG>(std::lround(addr.bottom)) };
    ClientToScreen(s.hwnd, &tl);
    ClientToScreen(s.hwnd, &br);
    RECT anchor{ tl.x, tl.y, br.x, br.y };
    const float addr_w = std::max(1.0f, addr.right - addr.left);
    s.menu->SetAnchorRect(anchor);
    s.menu->SetFilterMinWidth(addr_w / std::max(0.01f, s.scale));
    s.menu->SetInitialFilterText(prefill);
    s.menu->SetSelectAllOnOpen(select_all);
    s.menu->SetHoverFirstOnOpen(hover_first);
    // ">": twelve rows, then the list scrolls.
    if (mode == OmnibarMode::Command) s.menu->SetMaxVisibleRows(12);
    // A typed ">" switches any omnibar but the project list to commands.
    if (mode != OmnibarMode::Project)
        s.menu->SetFilterLead(L">", l10n::Get(l10n::StringId::OmnibarCommand));
    s.menu->SetFilterPlaceholder(l10n::Get(
        mode == OmnibarMode::Command ? l10n::StringId::OmnibarCommand :
        mode == OmnibarMode::Project ? l10n::StringId::OmnibarProject :
                                       l10n::StringId::OmnibarDefault));

    const bool project_only = mode == OmnibarMode::Project;
    std::vector<std::wstring> alias_paths;
    // What every action is now; nothing changes while the palette is open.
    std::vector<app::actions::ActionView> actions = app::actions::ListActions(s);
    app::actions::AppendExtensionActions(s, actions);
    auto rebuild = [&s, project_only, &alias_paths, &actions](const std::wstring& query) {
        const auto parsed = app::ParseOmnibarQuery(query, project_only);
        s.paletteQuery = query;
        bool folders_only = parsed.kind == app::OmnibarQuery::Kind::Project;
        std::wstring prefix;
        if (parsed.kind == app::OmnibarQuery::Kind::Project) {
            folders_only = true;
            prefix = ProjectSearchRoot(s);
        }
        const bool run_search = parsed.kind != app::OmnibarQuery::Kind::Command &&
                                (!parsed.needle.empty() || project_only) &&
                                (parsed.kind == app::OmnibarQuery::Kind::Search ||
                                 !app::LooksLikeFilesystemPath(parsed.needle));
        const auto compiled = index::ParseQuery(parsed.needle);
        const std::wstring filename_needle = index::FilenameQueryText(parsed.needle);
        const bool skip_live = compiled.content.present() && filename_needle.empty() &&
                               compiled.path_prefix.empty() && !index::QueryHasExtFilter(compiled) &&
                               !index::QueryHasNameFilter(compiled) && !index::QueryHasFolderFilter(compiled);
        if (run_search && !skip_live) {
            const bool same = parsed.needle == s.paletteIssuedNeedle &&
                              prefix == s.paletteIssuedPrefix &&
                              folders_only == s.paletteIssuedFolders;
            if (!same) {
                s.paletteIssuedNeedle = parsed.needle;
                s.paletteIssuedPrefix = prefix;
                s.paletteIssuedFolders = folders_only;
                s.paletteHits.clear();
                s.paletteTotal = 0;
                s.paletteSearching = true;
                index::Query q;
                q.needle = filename_needle.empty() ? parsed.needle : filename_needle;
                q.path_prefix = prefix.empty() ? compiled.path_prefix : prefix;
                q.folders_only = folders_only;
                q.limit = 24;
                q.rank = true;
                s.paletteSearchId = ++s.nextIndexReq;
                DispatchIndexSearch(s, q, s.paletteSearchId);
            }
        } else {
            s.paletteSearchId = ++s.nextIndexReq; // Invalidate results from the previous mode.
            s.paletteIssuedNeedle.clear();
            s.paletteIssuedPrefix.clear();
            s.paletteIssuedFolders = false;
            s.paletteHits.clear();
            s.paletteTotal = 0;
            s.paletteSearching = false;
        }
        const std::wstring current = ActiveTab(s) ? ActiveTab(s)->current_path : L"";
        std::vector<ui::FluentMenuItem> commands;
        if (parsed.kind == app::OmnibarQuery::Kind::Command ||
            (parsed.kind == app::OmnibarQuery::Kind::Mixed && !app::LooksLikeFilesystemPath(parsed.needle)))
            commands = app::actions::PaletteRows(actions, parsed.needle,
                parsed.kind == app::OmnibarQuery::Kind::Command ? app::actions::PaletteMode::Commands
                                                                : app::actions::PaletteMode::Mixed,
                PaletteUsed(), AiAssistantEnabled(s));
        if (parsed.kind == app::OmnibarQuery::Kind::Command) {
            auto contributed = extensions::native::PackageEntries(parsed.needle);
            commands.insert(commands.begin(), std::make_move_iterator(contributed.begin()),
                            std::make_move_iterator(contributed.end()));
        }
        auto items = app::BuildCommandPalette(query, std::move(commands), s.places.RecentFolderPaths(),
                                              s.paletteHits, project_only, s.paletteTotal, current);
        // 别名: aliased folders lead ("fbb" or 发布包 → that folder).
        alias_paths.clear();
        if (parsed.kind == app::OmnibarQuery::Kind::Mixed && !parsed.needle.empty() &&
            !app::LooksLikeFilesystemPath(parsed.needle)) {
            std::vector<ui::FluentMenuItem> aliased;
            for (const auto& e : app::AliasStore::Instance().Suggest(parsed.needle, 6)) {
                ui::FluentMenuItem item;
                item.command = app::CmdAliasBase + static_cast<int>(alias_paths.size());
                item.text = e.alias;
                item.glyph = L"\xE8B7";  // folder
                item.shortcut = e.path;
                item.shortcut_inline = true;
                item.tooltip = e.path;
                alias_paths.push_back(e.path);
                aliased.push_back(std::move(item));
            }
            if (!aliased.empty()) {
                aliased.back().separator_after = !items.empty();
                items.insert(items.begin(), std::make_move_iterator(aliased.begin()),
                             std::make_move_iterator(aliased.end()));
            }
        }
        if (s.paletteSearching) {
            ui::FluentMenuItem wait;
            wait.text = l10n::Get(l10n::StringId::Searching);
            wait.enabled = false;
            items.insert(items.begin(), std::move(wait));
        }
        if (items.empty()) {
            ui::FluentMenuItem none;
            none.text = l10n::Get(query.empty()
                ? l10n::StringId::SearchInputPrompt : l10n::StringId::NoMatches);
            none.enabled = false;
            items.push_back(std::move(none));
        }
        return items;
    };

    POINT pt{ tl.x, br.y };
    const int cmd = s.menu->TrackPopup(pt, rebuild(prefill), rebuild, false);
    s.paletteSearchId = ++s.nextIndexReq;
    s.paletteSearching = false;
    s.paletteIssuedNeedle.clear();
    s.addressEditing = false;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    if (cmd >= app::CmdAliasBase && cmd < app::CmdAliasBase + 16) {
        const size_t index = static_cast<size_t>(cmd - app::CmdAliasBase);
        if (index < alias_paths.size()) NavigateTo(s, alias_paths[index]);
        return;
    }
    if (HandleNativeCommandPin(s, cmd)) return;
    if (extensions::native::HandleContributedCommand(s, cmd)) return;
    if (extensions::native::HandlePackageCommand(s, cmd)) return;
    if (cmd == app::actions::kPaletteAskAssistant) {
        // Fills the assistant's box; the user reads it and presses Enter.
        if (!AiAssistantEnabled(s)) return;
        const auto q = app::ParseOmnibarQuery(s.paletteQuery, project_only);
        AiAssistantOpen(s);
        AiAssistantFillComposer(s, q.needle);
        return;
    }
    if (app::actions::IsPaletteCommand(cmd)) {
        const int offset = cmd - app::actions::kPaletteCmdBase;
        const int action = offset / app::actions::kPaletteStride;
        RememberPaletteAction(action);
        app::actions::RunAction(s, action, offset % app::actions::kPaletteStride - 1);
        return;
    }
    if (cmd != app::CmdNone) {
        // A choice row (排序 → 名称) runs its menu command as it is.
        RememberPaletteAction(app::actions::ActionOfMenuCommand(s, cmd));
        DispatchMenuCommand(s, cmd);
        return;
    }
    if (!s.menu->LastFilterCommitted()) return;
    const auto q = app::ParseOmnibarQuery(s.menu->LastFilterQuery(), project_only);
    if (q.kind == app::OmnibarQuery::Kind::Search) {
        if (!q.needle.empty()) {
            NavigateTo(s, app::MakeSearchPath(q.needle));
        }
        return;
    }
    if (q.kind == app::OmnibarQuery::Kind::Command) return;
    if (q.needle.empty()) return;
    bool shortcut = false;
    const std::wstring path = AddressNavigationTarget(q.needle, &shortcut);
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (shortcut || app::LooksLikeFilesystemPath(q.needle) || attrs != INVALID_FILE_ATTRIBUTES)
        NavigateTo(s, path);
}
void ShowRecyclePlaceMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    const bool can_empty = !s.recycle_info.valid || s.recycle_info.items > 0;
    const int cmd = s.menu->TrackPopup(screen_pt, app::BuildRecyclePlaceMenu(can_empty));
    if (cmd != app::CmdNone) DispatchMenuCommand(s, cmd);
}
void ApplyAppWindowChrome(AppState& s) {
    if (!s.hwnd) return;
    const auto eff = EffectiveThemeMaterial(s.appPrefs, s.darkMode);
    s.globalSearchWindow.SetAppearance(s.darkMode, eff.effect, eff.background_image, s.accentColor);
    // Any selected image takes over the window base: sampled as material for
    // Mica/Acrylic, drawn as-is when the effect is None.
    if (eff.effect == ui::WindowEffect::LiquidGlass && !s.safeMode) {
        // The live WUC tree owns both the backdrop and the client frame.
        ui::ApplyWindowEffect(s.hwnd, eff.effect, s.darkMode);
        s.backdropActive = true;
        return;
    }
    const bool sample_image = !eff.background_image.empty();
    if (sample_image) {
        ui::ApplyWindowEffect(s.hwnd, ui::WindowEffect::None, s.darkMode);
        s.backdropActive = true;
        return;
    }
    s.backdropActive = ui::ApplyWindowEffect(s.hwnd, eff.effect, s.darkMode);
}

// The picker draws its list with the main window's renderer; hand it the
// same list style so rows look identical.
static ui::FolderPickerSpec MakePickerSpec(const AppState& s, ui::PickerMode mode) {
    ui::FolderPickerSpec spec;
    spec.mode = mode;
    spec.persist_layout = true;  // size, folds and section order, as the takeover dialogs keep them
    app::ApplyPickerAppearanceToSpec(app::PickerAppearanceFromPrefs(s.appPrefs), spec);
    return spec;
}

bool PickImageFile(AppState& s, std::wstring& path) {
    ui::FolderPickerSpec spec = MakePickerSpec(s, ui::PickerMode::Image);
    return ui::ShowFolderPicker(s.hwnd, spec, s.darkMode, s.accentColor, path);
}

bool PickToolbarAppFile(AppState& s, HWND owner, std::wstring& path) {
    ui::FolderPickerSpec spec = MakePickerSpec(s, ui::PickerMode::File);
    spec.title = l10n::Get(l10n::StringId::ToolbarAppPickerTitle);
    spec.filters = {{l10n::Get(l10n::StringId::ToolbarAppPickerFilter) + L" (*.exe; *.lnk)", L"*.exe;*.lnk"}};
    wchar_t programs[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_PROGRAMS, nullptr, 0, programs)))
        spec.initial_path = programs;
    ui::FilePickerResult result;
    if (!ui::ShowFilePicker(owner ? owner : s.hwnd, spec, s.darkMode, s.accentColor, result) || result.paths.empty())
        return false;
    path = result.paths.front();
    return true;
}

bool PickFolder(AppState& s, std::wstring& path, const wchar_t* title, std::wstring_view history_key,
                std::wstring_view initial) {
    ui::FolderPickerSpec spec = MakePickerSpec(s, ui::PickerMode::Folder);
    spec.title = title ? title : L"";
    // Empty when this entry point has no history: the picker's last folder.
    spec.initial_path = initial.empty() ? std::wstring(s.appPrefs.PickerFolder(history_key))
                                        : std::wstring(initial);
    if (!ui::ShowFolderPicker(s.hwnd, spec, s.darkMode, s.accentColor, path)) return false;
    if (!path.empty() && s.appPrefs.RememberPickerFolder(history_key, path)) s.appPrefs.Save();
    return true;
}

D2D1_COLOR_F ResolveAccentColor(const app::AppPrefs& prefs, bool dark) {
    // While a theme pack with an accent is active: the theme flyout's 微调
    // accent if one was picked, else the pack's (theme_packs.h).
    uint32_t rgb = 0;
    if (const ui::ThemePalette* palette = ui::ActiveThemePalette(); palette && palette->has_accent)
        return app::ParseAccentRgb(prefs.ui_theme_accent, rgb) ? ui::HexColor(rgb) : ui::ThemePaletteAccent(*palette, dark);
    if (app::ParseAccentRgb(prefs.accent_rgb, rgb))
        return ui::HexColor(rgb);
    return dark || prefs.accent_follow_system ? ui::GetAccentColor() : ui::HexColor(0x527D70);
}

void ApplyAccentFromPrefs(AppState& s, bool snap_picker) {
    uint32_t rgb = 0;
    const bool custom = app::ParseAccentRgb(s.appPrefs.accent_rgb, rgb);
    const bool follow = !custom && (s.darkMode || s.appPrefs.accent_follow_system);
    if (!custom && !follow) rgb = 0x527D70;
    s.accentColor = ResolveAccentColor(s.appPrefs, s.darkMode);
    s.globalSearchWindow.SetAppearance(s.darkMode, ui::WindowEffectFromId(s.appPrefs.window_effect),
        s.appPrefs.background_image, s.accentColor);
    s.bloom_accent.SetSelection(follow, rgb, snap_picker);
    if (s.menu) s.menu->SetTheme(s.darkMode, s.accentColor);
    if (s.operationWindow) s.operationWindow->SetTheme(s.darkMode, s.accentColor);
    if (s.quickPreview && s.quickPreview->visible()) s.quickPreview->SetAccent(s.accentColor);
    SyncPinnedPreviewsAccent(s.core, s.accentColor);
}

namespace {

bool QuickPreviewItemAt(AppState& s, const app::Tab& tab, int index, ui::QuickPreviewItem& item) {
    if (!tab.snapshot || index < 0 || index >= static_cast<int>(tab.EntryCount())) return false;
    const fs::DirEntry& entry = tab.EntryAt(static_cast<size_t>(index));
    if (entry.pc_launcher || entry.pc_device) return false;  // 网盘程序入口 / phones: no file to preview
    // Folders preview as a contents listing; not in This PC (whole drives),
    // the recycle bin or other virtual locations.
    if (entry.is_dir && (tab.current_path.empty() || IsRecycleTab(&tab) ||
                         fs::IsVirtualPath(tab.current_path)))
        return false;
    item.path = EntryFullPath(tab, index);
    item.name = entry.name;
    item.attrs = entry.attrs;
    item.size = entry.size;
    item.modified = (static_cast<uint64_t>(entry.mtime.dwHighDateTime) << 32) |
                    entry.mtime.dwLowDateTime;
    if (item.path.empty()) return false;
    item.starred = s.places.IsStarred(item.path);
    item.read_only = IsRecycleTab(&tab) || tab.net_readonly;
    return true;
}

// Row of the previewed entry in the focused tab, or -1 once it is gone.
// Names are compared first so the full-path build only runs on candidates.
int QuickPreviewEntryIndex(const app::Tab& tab, const ui::QuickPreviewItem& item) {
    if (!tab.snapshot || item.path.empty()) return -1;
    if (tab.selected_index >= 0 && EntryFullPath(tab, tab.selected_index) == item.path)
        return tab.selected_index;
    const int count = static_cast<int>(tab.EntryCount());
    for (int i = 0; i < count; ++i) {
        if (tab.EntryAt(static_cast<size_t>(i)).name != item.name) continue;
        if (EntryFullPath(tab, i) == item.path) return i;
    }
    return -1;
}

// The photo viewer's filmstrip: the media kind of every row on screen and the
// files around the selected one. Only when `item` is that selection.
void AttachQuickPreviewGallery(AppState& s, ui::QuickPreviewItem& item) {
    item.gallery.reset();
    item.gallery_row = -1;
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || !s.pane || item.path.empty() || tab->selected_index < 0) return;
    if (EntryFullPath(*tab, tab->selected_index) != item.path) return;
    ui::PaneViewModel pane;
    app::FillPaneViewModel(pane, *s.pane, &s.places);
    const int count = static_cast<int>(pane.EntryCount());
    const int current = pane.ViewIndex(tab->selected_index);
    const int entries = static_cast<int>(tab->EntryCount());
    if (count <= 0 || current < 0 || current >= count) return;
    item.gallery_row = current;
    const auto* tree = tab->TreeEntries();
    const bool immutable = !pane.content_results && pane.snapshot && static_cast<size_t>(entries) == pane.snapshot->size() &&
        pane.snapshot.get() == (tree ? tree : tab->snapshot.get());
    const auto kind_at = [&](int row) -> uint8_t {
        const int source = pane.SourceIndex(row);
        if (source < 0 || source >= entries) return 0;
        const auto classify = [](const fs::DirEntry& e) -> uint8_t {
            return e.is_dir || e.pc_launcher || e.pc_device ? 0 :
                static_cast<uint8_t>(ui::QuickPreviewMediaKind(e.name));
        };
        return immutable ? classify((*pane.snapshot)[source]) : classify(tab->EntryAt(source));
    };
    const auto entry_at = [&](int row) {
        ui::QuickPreviewGalleryEntry e;
        const int source = pane.SourceIndex(row);
        if (source >= 0 && source < entries) {
            const fs::DirEntry& entry = tab->EntryAt(static_cast<size_t>(source));
            if (!entry.pc_launcher && !entry.pc_device) {
                e.path = EntryFullPath(*tab, source);
                e.attrs = entry.attrs;
                e.size = entry.size;
                e.modified = (static_cast<uint64_t>(entry.mtime.dwHighDateTime) << 32) | entry.mtime.dwLowDateTime;
            }
        }
        return e;
    };
    item.gallery = app::BuildQuickPreviewGallery(current, count, immutable ? pane.snapshot : nullptr,
        pane.filter_map, tab->current_path, s.quickPreview->visible() ? s.quickPreview->item().gallery : nullptr,
        kind_at, entry_at);
}

} // namespace

bool QuickPreviewItemForRow(AppState& s, const app::Tab& tab, int index, ui::QuickPreviewItem& item) {
    return QuickPreviewItemAt(s, tab, index, item);
}

bool SelectedQuickPreviewItem(AppState& s, ui::QuickPreviewItem& item) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !QuickPreviewItemAt(s, *tab, tab->selected_index, item)) return false;
    // "6 / 12" in the preview header: the row among the rows on screen.
    if (s.pane) {
        ui::PaneViewModel pane;
        app::FillPaneViewModel(pane, *s.pane, &s.places);
        const int view = pane.ViewIndex(tab->selected_index);
        const int count = static_cast<int>(pane.EntryCount());
        if (view >= 0 && view < count) {
            item.position = view + 1;
            item.count = count;
        }
    }
    return true;
}

void ToggleQuickPreview(AppState& s) {
    if (HoldPreviewPin(s)) return;   // Space while holding the button keeps the peek open
    if (s.quickPreview->visible()) {
        s.quickPreview->Close();
        return;
    }
    if(DeferContentSelection(s,[](AppState& v){ToggleQuickPreview(v);},true)) return;
    ui::QuickPreviewItem item;
    if (!SelectedQuickPreviewItem(s, item)) return;
    OpenQuickPreview(s, item, true);
    // The preview could not come up (its window failed, the volume is going
    // away): say so instead of a Space that does nothing.
    if (!s.quickPreview->visible())
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Suggest,
            l10n::Get(l10n::StringId::QuickPreviewUnavailable).c_str(),
            item.name + L" \u00B7 " + l10n::Get(l10n::StringId::QuickPreviewUnavailableHint).c_str(),
            {}, {}, 5000);
}

void OpenQuickPreview(AppState& s, const ui::QuickPreviewItem& item, bool activate) {
    s.detailsPreview.Close();
    PruneClosedPinnedPreviews(s.core);
    {
        const auto effect = s.appPrefs.background_image.empty()
            ? ui::WindowEffectFromId(s.appPrefs.window_effect)
            : ui::WindowEffect::None;
        // Grow the preview out of the selected item's icon (screen point).
        POINT origin{};
        const POINT* zoom_from = nullptr;
        if (app::Tab* tab = ActiveTab(s); tab && s.pane) {
            ui::PaneViewModel pane;
            app::FillPaneViewModel(pane, *s.pane, &s.places);
            const int view = pane.ViewIndex(tab->selected_index);
            if (view >= 0) {
                const D2D1_RECT_F bounds = FocusedPaneRect(s);
                const D2D1_RECT_F list = s.renderer.PaneListRect(pane, bounds);
                const D2D1_RECT_F cell = s.renderer.ItemRectInPane(pane, bounds, view);
                const float cy = (cell.top + cell.bottom) * 0.5f;
                const float row_h = cell.bottom - cell.top;
                // Wide rows (details/list): the icon sits at the left edge;
                // icon grids: the cell centre.
                const float cx = cell.right - cell.left > row_h * 3.0f
                    ? cell.left + row_h * 0.8f : (cell.left + cell.right) * 0.5f;
                if (cy >= list.top && cy <= list.bottom) {
                    origin = POINT{static_cast<LONG>(cx), static_cast<LONG>(cy)};
                    ClientToScreen(s.hwnd, &origin);
                    zoom_from = &origin;
                }
            }
        }
        const auto occupied = VisiblePinnedPreviewRects(s.core);
        s.quickPreview->Initialize(s.hwnd, WM_QUICK_PREVIEW_NAVIGATE,
                                   WM_QUICK_PREVIEW_OPEN, WM_QUICK_PREVIEW_COMMAND);
        s.quickPreview->SetAccent(s.accentColor);
        s.quickPreview->SetOptions(QuickPreviewOptionsFromPrefs(s.appPrefs));
        ui::QuickPreviewItem shown = item;
        AttachQuickPreviewGallery(s, shown);
        s.quickPreview->Show(shown, s.darkMode, effect, s.safeMode, zoom_from, activate,
                             occupied.empty() ? nullptr : &occupied);
        s.quickPreviewSelection.Reset(item.path);
    }
}

void NavigateQuickPreview(AppState& s, int direction, int target_view) {
    app::Tab* tab = ActiveTab(s);
    if (!tab || !s.pane) return;
    ui::PaneViewModel pane;
    app::FillPaneViewModel(pane, *s.pane, &s.places);
    const int count = static_cast<int>(pane.EntryCount());
    if (count <= 0) return;
    const int current = pane.ViewIndex(tab->selected_index);
    const int view = target_view >= 0 ? app::QuickPreviewJumpTarget(current, count, target_view)
                                      : app::QuickPreviewNavigationTarget(current, count, direction);
    if (view < 0) return;
    tab->MoveFocus(pane.SourceIndex(view), false);
    EnsureRowVisible(s, *tab, tab->selected_index);
    auto update=[](AppState& v) {
        ui::QuickPreviewItem item;
        if(v.quickPreview->visible() && SelectedQuickPreviewItem(v,item)) {
            AttachQuickPreviewGallery(v, item);
            v.quickPreview->Update(item);
        }
    };
    if(!DeferContentSelection(s,update,true)) update(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void SyncDetailsPreview(AppState& s) {
    auto* tab = ActiveTab(s);
    const auto bounds = s.renderer.DetailsPreviewBounds();
    ui::QuickPreviewItem item;
    if (s.hidden_to_tray || !s.showDetailsPanel || !s.detailsPreviewEnabled || IsIconic(s.hwnd) ||
        s.quickPreview->visible() || !tab || tab->loading || tab->SelectedCount() != 1 ||
        bounds.right <= bounds.left || bounds.bottom <= bounds.top ||
        !SelectedQuickPreviewItem(s, item)) {
        s.detailsPreview.Close();
        s.detailsPreview.SetEmbeddedOcclusion({});
        return;
    }
    RECT rect{static_cast<LONG>(bounds.left), static_cast<LONG>(bounds.top),
              static_cast<LONG>(bounds.right), static_cast<LONG>(bounds.bottom)};
    s.detailsPreview.InitializeEmbedded(s.hwnd, WM_DETAILS_PREVIEW_NAVIGATE,
        WM_DETAILS_PREVIEW_OPEN, WM_DETAILS_PREVIEW_COMMAND);
    s.detailsPreview.SetAccent(s.accentColor);
    s.detailsPreview.SetOptions(QuickPreviewOptionsFromPrefs(s.appPrefs));
    const auto& shown = s.detailsPreview.item();
    if (!s.detailsPreview.visible() || s.detailsPreviewDark != s.darkMode ||
        shown.path != item.path || shown.size != item.size ||
        shown.modified != item.modified || shown.attrs != item.attrs) {
        s.detailsPreviewDark = s.darkMode;
        s.detailsPreview.ShowEmbedded(item, rect, s.darkMode, s.safeMode);
    }
    else {
        s.detailsPreview.SetEmbeddedBounds(rect);
        s.detailsPreview.SetStarred(item.starred);
    }
    // Visible() includes the closing animation. Keep the same preview session
    // and scroll position; restore its whole region only once the flyout is gone.
    SyncDetailsPreviewOcclusion(s);
}

void SyncQuickPreview(AppState& s) {
    SyncPinnedPreviewsStarred(s.core, s.places);
    if (!s.quickPreview->visible()) {
        s.quickPreviewAnchorView = -1;
        return;
    }
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || tab->loading) return;
    const ui::QuickPreviewItem shown = s.quickPreview->item();
    const int index = QuickPreviewEntryIndex(*tab, shown);
    if (index >= 0) {
        s.quickPreviewAnchorView = -1;
        ui::QuickPreviewItem fresh;
        if (!QuickPreviewItemAt(s, *tab, index, fresh)) return;
        if (fresh.modified != shown.modified || fresh.size != shown.size ||
            fresh.attrs != shown.attrs) {
            s.quickPreview->Update(fresh);  // content changed on disk: reload
        } else {
            s.quickPreview->SetStarred(fresh.starred);
        }
        return;
    }
    // The previewed entry left the listing. After an in-preview delete step
    // to the nearest remaining file at the same view row; otherwise close.
    const int anchor = s.quickPreviewAnchorView;
    s.quickPreviewAnchorView = -1;
    if (anchor >= 0) {
        const ui::WindowViewModel vm = BuildVm(s);
        const int count = static_cast<int>(vm.pane.EntryCount());
        if (count > 0) {
            const int start = std::clamp(anchor, 0, count - 1);
            const auto try_row = [&](int view) {
                ui::QuickPreviewItem next;
                const int source = vm.pane.SourceIndex(view);
                if (!QuickPreviewItemAt(s, *tab, source, next)) return false;
                tab->SelectOnly(source);
                EnsureRowVisible(s, *tab, source);
                AttachQuickPreviewGallery(s, next);
                s.quickPreview->Update(next);
                InvalidateRect(s.hwnd, nullptr, FALSE);
                return true;
            };
            for (int view = start; view < count; ++view) if (try_row(view)) return;
            for (int view = start - 1; view >= 0; --view) if (try_row(view)) return;
        }
    }
    s.quickPreview->Close();
}

void EnsureEditVisuals(AppState& s);

// The hosted edits use a GDI font sized from the typography settings.
static void RefreshEditFonts(AppState& s) {
    if (s.editFont) {
        DeleteObject(s.editFont);
        s.editFont = nullptr;
    }
    EnsureEditVisuals(s);
    if (s.hwndAddressEdit)
        SendMessageW(s.hwndAddressEdit, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), TRUE);
    if (s.hwndRenameEdit)
        SendMessageW(s.hwndRenameEdit, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), TRUE);
    if (s.hwndTagRenameEdit)
        SendMessageW(s.hwndTagRenameEdit, WM_SETFONT, reinterpret_cast<WPARAM>(s.editFont), TRUE);
}

void ApplySettingsEffects(AppState& s, app::SettingsEffect effects) {
    // Cheap when unchanged; 文件夹最近变化 (ChangeTracking) also feeds it.
    s.renderer.SetMtimeHint(app::MtimeHintFromPrefs(s.appPrefs));
    s.renderer.SetItemClick(s.appPrefs.single_click_open, s.appPrefs.name_highlight, s.appPrefs.item_checkboxes);
    if (app::HasEffect(effects, app::SettingsEffect::FileVisibility)) {
        ForEachPane(s, [&](app::Pane& pane) {
            if (auto* tab = pane.ActiveTab()) {
                tab->SetShowHiddenFiles(s.appPrefs.show_hidden_files);
                tab->SetShowProtectedOsFiles(s.appPrefs.show_protected_os_files);
            }
        });
        s.scrollTargetY = 0.0f;
    }
    if (app::HasEffect(effects, app::SettingsEffect::Accent))
        ApplyAccentFromPrefs(s, false);
    if (app::HasEffect(effects, app::SettingsEffect::WindowMaterial)) {
        s.renderer.InvalidateWallpaper();
        ApplyAppWindowChrome(s);
    }
    if (app::HasEffect(effects, app::SettingsEffect::MenuMaterial))
        ui::FluentMenu::SetAcrylicEnabled(s.appPrefs.menu_acrylic && !s.safeMode);
    if (app::HasEffect(effects, app::SettingsEffect::UiFontSize)) {
        ui::typography::SetUiFontScale(s.appPrefs.ui_font_scale);
        // Formats and cached widths carry the previous size.
        ui::typography::InvalidateCaches();
        s.compositor.RecreateTextFormats(s.scale);
        s.renderer.InvalidateTypography();
        RefreshEditFonts(s);
    }
    if (app::HasEffect(effects, app::SettingsEffect::RowHeight) ||
        app::HasEffect(effects, app::SettingsEffect::UiFontSize)) {
        const int row_height = app::EffectiveRowHeightDip(s.appPrefs.row_height, s.appPrefs.ui_font_scale);
        s.renderer.SetRowHeightDip(static_cast<float>(row_height));
        if (s.menu)
            s.menu->SetRowHeightDip(static_cast<float>(app::MenuRowHeightDip(row_height)));
    }
    if (app::HasEffect(effects, app::SettingsEffect::LayoutMetrics)) {
        s.renderer.SetSidebarWidthDip(static_cast<float>(s.appPrefs.sidebar_width));
        s.renderer.SetSearchBarWidth(static_cast<float>(s.appPrefs.ui_search_width));
        s.renderer.SetPaneGapDip(static_cast<float>(s.appPrefs.ui_spacing));
        app::SetSplitGapFromSpacing(s.appPrefs.ui_spacing);
        s.renderer.SetBarHeightDip(static_cast<float>(s.appPrefs.ui_bar_height));
    }
    if (app::HasEffect(effects, app::SettingsEffect::LayoutMetrics) || app::HasEffect(effects, app::SettingsEffect::RowHeight))
        RefreshLayoutSurfaces(s);
    if (app::HasEffect(effects, app::SettingsEffect::ListStyle)) {
        ui::SetHideKnownExtensions(!s.appPrefs.show_file_extensions);
        s.renderer.SetListStyle(s.appPrefs.list_smart_date, s.appPrefs.list_zebra_rows,
                                s.appPrefs.list_size_bar, s.appPrefs.list_tag_name_color,
                                s.appPrefs.list_selection_outline);
        s.renderer.SetDimInactivePanes(s.appPrefs.dim_inactive_panes);
        s.renderer.SetTreeSticky(s.appPrefs.list_tree_sticky);
        s.renderer.SetScrollPastEnd(s.appPrefs.list_scroll_past_end);
        s.renderer.SetDetailsColumns(s.appPrefs.details_columns);
        s.renderer.SetDetailsColumnOrder(s.appPrefs.details_column_order);
        s.renderer.SetRowActions(app::RowActionMask(s.ctxMenuPrefs.builtin_hidden,
            s.ctxMenuPrefs.BuiltinOrder(app::BuiltinMenuSurface::RowButtons)));
        s.renderer.SetThumbnailBadges(s.appPrefs.list_thumbnail_badges);
        s.renderer.SetFolderCardStyle(s.appPrefs.folder_card_style);
        s.renderer.SetFolderCardLook(s.appPrefs.folder_card_preset, s.appPrefs.folder_card_photos,
            s.appPrefs.folder_card_tags, s.appPrefs.folder_card_fan,
            s.appPrefs.folder_card_glass);
        app::SetMediaColumnsEnabled(s.appPrefs.media_columns, s.appPrefs.media_views);
        app::SetExtensionColumnPrefs(s.appPrefs.extension_columns_hidden, s.appPrefs.extension_column_widths);
    }
    if (app::HasEffect(effects, app::SettingsEffect::FolderSort)) {
        app::SetFolderSortMode(app::FolderSortModeFromInt(s.appPrefs.folder_sort_mode));
        // Cached snapshots hold the previous order; drop and re-sort what is visible.
        for (const auto& path : VisibleFolderPaths(s)) {
            s.store.MarkDirty(path);
            RefreshPath(s, path, RefreshReason::Explicit);
        }
        InvalidateRect(s.hwnd, nullptr, FALSE);
    }
    if (app::HasEffect(effects, app::SettingsEffect::TextRendering)) {
        ui::typography::SetTextRenderMode(static_cast<ui::typography::TextRenderMode>(s.appPrefs.text_render));
        s.compositor.UpdateTextRenderingParams(nullptr);
        // Cached widths were measured by the previous rasterizer.
        ui::typography::InvalidateCaches();
        s.compositor.RecreateTextFormats(s.scale);
        s.renderer.InvalidateTypography();
    }
    if (app::HasEffect(effects, app::SettingsEffect::TrayDeckIcon))
        s.renderer.SetTrayIconDip(static_cast<float>(s.appPrefs.tray_icon_size));
    if (app::HasEffect(effects, app::SettingsEffect::TrayVisibility))
        s.tray_controller.SetVisible(WantsTrayIcon(s, s.hidden_to_tray));
    if (app::HasEffect(effects, app::SettingsEffect::GlobalSearch))
        ApplyGlobalSearchSettings(s);
    if (app::HasEffect(effects, app::SettingsEffect::StatusBarPerformance))
        s.showFps = s.forceStatusPerformance || s.appPrefs.show_status_performance;
    if (app::HasEffect(effects, app::SettingsEffect::Language)) {
        l10n::SetLanguage(s.appPrefs.language);
        RefreshSidebarModel(s);
        ui::typography::InvalidateCaches();
        s.compositor.RecreateTextFormats(s.scale);
        s.renderer.InvalidateTypography();
        RefreshEditFonts(s);
        if (s.pane) {
            ForEachPane(s, [&](app::Pane& pane) {
                if (IsSettingsTab(pane.ActiveTab()))
                    pane.ActiveTab()->virtual_title = l10n::Get(l10n::StringId::Settings);
            });
        }
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

app::SettingsTaskCompletion SettingsCompletion(HWND hwnd) {
    return [hwnd](app::SettingsTaskResult result) {
        auto* message = new app::SettingsTaskResult(std::move(result));
        if (!PostMessageW(hwnd, WM_SETTINGS_TASK_RESULT, 0,
                          reinterpret_cast<LPARAM>(message))) delete message;
    };
}
void ToggleTheme(AppState& s) {
    SetThemeMode(s, s.darkMode ? 1 : 2);
}
void SetThemeMode(AppState& s, int mode) {
    // Circular reveal (motion v2 "theme"): keep the frame the old theme
    // painted, then let the new one grow over it from the pointer.
    const ui::ThemeMode next = mode == 1 ? ui::ThemeMode::Light : mode == 2 ? ui::ThemeMode::Dark : ui::ThemeMode::Auto;
    const bool reveal = s.hwnd && IsWindowVisible(s.hwnd) && !IsIconic(s.hwnd) &&
        ui::motion::SystemAnimationsEnabled() && !ui::IsHighContrast() && !s.shot_high_contrast &&
        ui::ShouldUseDarkMode(next) != s.darkMode;
    if (reveal) {
        s.compositor.CaptureNextFrame();
        RedrawWindow(s.hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        s.compositor.CancelCaptureNextFrame();
        if (s.compositor.HeldFrame()) {
            RECT rc{};
            GetClientRect(s.hwnd, &rc);
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(s.hwnd, &pt);
            if (!PtInRect(&rc, pt)) pt = POINT{rc.right / 2, rc.bottom / 2};
            s.themeReveal.start = ui::motion::NowMs();
            s.themeReveal.x = static_cast<float>(pt.x);
            s.themeReveal.y = static_cast<float>(pt.y);
            if (s.framePump.Running()) s.framePump.Arm();
        }
    }
    s.appPrefs.theme_mode = std::clamp(mode, 0, 2);
    s.appPrefs.Save();
    s.themeOverride = mode == 1 ? ui::ThemeMode::Light : mode == 2 ? ui::ThemeMode::Dark : ui::ThemeMode::Auto;
    s.darkMode = ui::ShouldUseDarkMode(s.themeOverride);
    ApplyAccentFromPrefs(s, true);
    ApplyAppWindowChrome(s);
    if (s.editBrush) {
        DeleteObject(s.editBrush);
        s.editBrush = nullptr;
    }
    EnsureEditVisuals(s);
    if (s.hwndAddressEdit) InvalidateRect(s.hwndAddressEdit, nullptr, TRUE);
    if (s.hwndRenameEdit) InvalidateRect(s.hwndRenameEdit, nullptr, TRUE);
    if (s.hwndTagRenameEdit) InvalidateRect(s.hwndTagRenameEdit, nullptr, TRUE);
    if (s.hwndFilterEdit) InvalidateRect(s.hwndFilterEdit, nullptr, TRUE);
    if (s.operationWindow) s.operationWindow->SetTheme(s.darkMode, s.accentColor);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// ---- 界面 quick panel (ui_modes_mockup flyout) ----
namespace {
constexpr std::wstring_view kUiModeIds[3] = {L"zen", L"standard", L"pro"};

int UiModeIndex(const app::AppPrefs& p) {
    return p.ui_mode == L"zen" ? 0 : p.ui_mode == L"standard" ? 1 : 2;
}

// 状态栏项目 (status_items.h): the glyph and name of a built-in item, as the
// status bar menu and 编辑布局 › 状态栏 show it.
// Filter at presentation time only: a removed pack keeps its position and
// visibility preference in the saved layout, including imported layouts.
bool StatusItemAvailable(size_t item) {
    return item < app::kStatusItemIds.size() &&
           (app::kStatusItemIds[item] != L"git" || app::GitPackReady());
}

const wchar_t* StatusItemGlyph(int item) {
    static constexpr const wchar_t* kGlyphs[] = {L"\xE99A", L"\xE8FD", L"\xF003", L"\xE8B3", L"\xE7A7"};
    static_assert(std::size(kGlyphs) == app::kStatusItemIds.size());
    return item >= 0 && item < static_cast<int>(std::size(kGlyphs)) ? kGlyphs[item] : L"";
}

std::wstring StatusItemName(int item) {
    using I = l10n::StringId;
    static constexpr I kNames[] = {I::AiAsstChipLabel, I::UilStItemCount, I::UilStItemGit, I::UilStItemSel, I::Undo};
    static_assert(std::size(kNames) == app::kStatusItemIds.size());
    return item >= 0 && item < static_cast<int>(std::size(kNames)) ? std::wstring(l10n::Get(kNames[item])) : std::wstring();
}

ui::LayoutPanelState LayoutPanelStateOf(const AppState& s) {
    const app::AppPrefs& p = s.appPrefs;
    ui::LayoutPanelState st;
    st.mode = UiModeIndex(p);
    // Changes from the base: the preset, or a pack / saved layout over it (layout_sources.h).
    st.changed = LayoutBaseChanges(s);
    st.base_label = LayoutBaseLabel(s, &st.base_preset);
    for (const auto& source : AvailableLayoutSources(s)) {
        ui::LayoutPanelChip chip;
        chip.label = source.label;
        chip.saved = source.saved;
        chip.has_dot = source.has_dot;
        chip.dot = source.dot;
        chip.selected = source.key == p.ui_layout_source && st.changed == 0;
        st.chips.push_back(std::move(chip));
    }
    using T = ui::LayoutPanelToggle;
    const auto set = [&](T t, bool on) { st.toggles[static_cast<size_t>(t)] = on; };
    set(T::Tabs, p.ui_show_tabs);
    set(T::SidebarLite, p.ui_sidebar_lite);
    set(T::Details, s.showDetailsPanel);
    set(T::StatusBar, p.ui_status_bar);
    set(T::Tray, !p.tray_hide_when_empty);
    set(T::Zebra, p.list_zebra_rows);
    set(T::SelectionFloat, p.ui_selection_float);
    set(T::Extensions, p.show_file_extensions);
    st.sizes = {p.sidebar_width, p.row_height, p.ui_search_width, p.ui_radius, p.ui_spacing, p.ui_bar_height};
    using G = ui::LayoutPanelSegment;
    // Docked splits into left / right; floating and hidden follow.
    const int sidebar_mode = std::clamp(p.ui_sidebar_mode, 0, 2);
    st.segments[static_cast<size_t>(G::Sidebar)] = sidebar_mode == 0 ? std::clamp(p.ui_sidebar_side, 0, 1) : sidebar_mode + 1;
    // 顶部 / 底部 / 并入 / 收起. 并入 needs the address row: with the address in
    // the title bar it is greyed out and the row reads 收起, as the window shows.
    const int command_mode = std::clamp(p.ui_command_mode, 0, 2);
    const bool title_address = p.vertical_tabs || (p.ui_address_in_title && !p.ui_show_tabs);
    st.segments[static_cast<size_t>(G::Commands)] = command_mode == 0 ? std::clamp(p.ui_command_dock, 0, 1)
        : command_mode == 1 && !title_address ? 2 : 3;
    if (title_address) st.disabled[static_cast<size_t>(G::Commands)] = 1u << 2;
    st.segments[static_cast<size_t>(G::Address)] = title_address ? 1 : 0;
    // Show the arrangement on screen, not a latent preference. Vertical
    // tabs already use the title bar; horizontal tabs take that slot.
    st.disabled[static_cast<size_t>(G::Address)] = p.vertical_tabs ? 0b11 : p.ui_show_tabs ? 0b10 : 0;
    st.segments[static_cast<size_t>(G::Density)] = LayoutDensity(s);  // v6 密度: bar, row and gap together
    st.segments[static_cast<size_t>(G::DetailsDock)] = s.showDetailsPanel ? std::clamp(p.ui_details_dock, 0, 1) + 1 : 0;
    // The window's own split; three or four panes and custom splits select nothing.
    const app::LayoutTab* live = LiveLayout(s);
    const app::LayoutPreset preset = live ? live->layout : app::LayoutPreset::Single;
    st.segments[static_cast<size_t>(G::Panes)] = preset == app::LayoutPreset::Single ? 0
        : preset == app::LayoutPreset::TwoVertical ? 1 : preset == app::LayoutPreset::TwoHorizontal ? 2 : -1;
    st.segments[static_cast<size_t>(G::ExtDock)] = std::clamp(p.ui_extension_dock, 0, 1);
    st.segments[static_cast<size_t>(G::SidebarFull)] = p.ui_sidebar_full ? 1 : 0;
    st.segments[static_cast<size_t>(G::PanelCards)] = p.ui_panel_cards ? 1 : 0;
    st.segments[static_cast<size_t>(G::AddressTitle)] = p.ui_address_title ? 1 : 0;
    // Only an address in the title bar without the tab strip reads as a title.
    if (!p.ui_address_in_title || p.ui_show_tabs || p.vertical_tabs)
        st.disabled[static_cast<size_t>(G::AddressTitle)] = 0b11;
    // 命令按钮: the commands not on the command row, actions before switches.
    constexpr size_t kSpareToolsShown = 11;
    for (const bool toggles : {false, true})
        for (size_t i = 0; i < std::size(kToolbarTools); ++i) {
            if (kToolbarTools[i].toggle != toggles || ToolbarToolPinned(s, app::kToolbarToolIds[i])) continue;
            if (st.spare_tools.size() >= kSpareToolsShown) { ++st.spare_more; continue; }
            st.spare_tools.push_back({static_cast<int>(i), kToolbarTools[i].glyph, WithoutEllipsis(std::wstring(l10n::Get(kToolbarTools[i].label)))});
        }
    // 标题栏按钮: the hidden ones, in their saved order, with the title bar's glyphs.
    static constexpr const wchar_t* kTitleGlyphs[] = {ui::command_icons::kGlyphWinSwitch, ui::command_icons::kGlyphUiLayout,
                                                      L"\xE713", L"\xE793", L"\xE99A"};
    static constexpr l10n::StringId kTitleNames[] = {l10n::StringId::WindowManage, l10n::StringId::TitleBtnLayout,
                                                     l10n::StringId::Settings, l10n::StringId::TooltipToggleTheme,
                                                     l10n::StringId::AiAsstTitle};
    static_assert(std::size(kTitleGlyphs) == app::kTitleButtonIds.size() && std::size(kTitleNames) == app::kTitleButtonIds.size());
    for (const auto& b : app::ParseTitleButtons(p.ui_title_buttons)) {
        if (b.Divider() || b.shown) continue;
        for (size_t k = 0; k < app::kTitleButtonIds.size(); ++k)
            if (b.id == app::kTitleButtonIds[k])
                st.spare_titles.push_back({static_cast<int>(k), std::wstring(kTitleGlyphs[k]), std::wstring(l10n::Get(kTitleNames[k]))});
    }
    // 状态栏: the built-in items switched off, in the bar's order.
    const uint32_t status_hidden = app::StatusItemsHiddenMask(p.ui_status_items);
    for (size_t k = 0; k < app::kStatusItemIds.size(); ++k)
        if (((status_hidden >> k) & 1u) && StatusItemAvailable(k))
            st.spare_status.push_back({static_cast<int>(k), std::wstring(StatusItemGlyph(static_cast<int>(k))),
                                       StatusItemName(static_cast<int>(k))});
    // 侧边栏分组: the hidden groups, in the sidebar's display order. 收藏夹 is not
    // hidden while the favorites bar shows it, so it is left out then.
    static constexpr const wchar_t* kSectionGlyphs[] = {L"\xE8A9", L"\xE718", L"\xE721", L"\xEDA2",
                                                        L"\xE8EC", L"\xE968", L"\xE753", L"\xE734"};
    static constexpr l10n::StringId kSectionNames[] = {
        l10n::StringId::SidebarWorkspaces, l10n::StringId::SidebarQuickAccess, l10n::StringId::SidebarSavedSearches,
        l10n::StringId::SidebarDrives, l10n::StringId::SidebarTags, l10n::StringId::SidebarNetworkLocations,
        l10n::StringId::SidebarCloudDrives, l10n::StringId::StarredItems};
    static_assert(std::size(kSectionGlyphs) == static_cast<size_t>(app::kSidebarSectionCount) &&
                  std::size(kSectionNames) == static_cast<size_t>(app::kSidebarSectionCount));
    const uint32_t hidden_sections = SidebarHiddenMaskWithBar(s);
    for (const int id : app::NormalizeSidebarOrder(s.sidebarOrder)) {
        if (id < 0 || id >= app::kSidebarSectionCount || ((hidden_sections >> id) & 1u) == 0) continue;
        if (id == static_cast<int>(app::SidebarSectionId::Starred) && FavoritesBarShown(s)) continue;
        const size_t k = static_cast<size_t>(id);
        st.spare_sections.push_back({id, std::wstring(kSectionGlyphs[k]), std::wstring(l10n::Get(kSectionNames[k]))});
    }
    if (sidebar_mode != 0) st.disabled[static_cast<size_t>(G::SidebarFull)] = 0b11;  // only a docked sidebar
    st.segments[static_cast<size_t>(G::Favorites)] = p.favorites_bar ? 1 : 0;
    return st;
}

// After a layout option changes: save, apply what the renderers cache (row
// height, list style) in every window, redraw, and show the panel the result.
void CommitUiLayout(AppState& s, app::SettingsEffect effects) {
    if (!s.isolatedTest) s.appPrefs.Save();
    app::ForEachWindowSharingCore(s, [&](AppState& window) { ApplySettingsEffects(window, effects); });
    RefreshLayoutSurfaces(s);
}

void FlipLayoutToggle(AppState& s, ui::LayoutPanelToggle toggle) {
    app::AppPrefs& p = s.appPrefs;
    app::SettingsEffect effect = app::SettingsEffect::None;
    using T = ui::LayoutPanelToggle;
    switch (toggle) {
    case T::Tabs: p.ui_show_tabs = !p.ui_show_tabs; break;
    case T::SidebarLite: p.ui_sidebar_lite = !p.ui_sidebar_lite; break;
    case T::Details:  // a window setting, as the toolbar's 详情窗格 button
        s.showDetailsPanel = !s.showDetailsPanel;
        s.renderer.SetDetailsPanelVisible(s.showDetailsPanel, true);
        break;
    case T::StatusBar: p.ui_status_bar = !p.ui_status_bar; break;
    case T::Tray: p.tray_hide_when_empty = !p.tray_hide_when_empty; break;
    case T::Zebra: p.list_zebra_rows = !p.list_zebra_rows; effect = app::SettingsEffect::ListStyle; break;
    case T::SelectionFloat: p.ui_selection_float = !p.ui_selection_float; break;
    case T::Extensions: p.show_file_extensions = !p.show_file_extensions; effect = app::SettingsEffect::ListStyle; break;
    case T::Count: return;
    }
    CommitUiLayout(s, effect);
}

// 设置 › 界面布局's 侧边栏 row: 固定 / 浮起 / 隐藏 (the side has its own row there).
void SetSidebarMode(AppState& s, int mode) {
    app::AppPrefs& p = s.appPrefs;
    mode = std::clamp(mode, 0, 2);
    if (p.ui_sidebar_mode == mode) return;
    p.ui_sidebar_mode = mode;
    app::ForEachWindowSharingCore(s, [](AppState& window) { CloseSidebarPeek(window); });
    CommitUiLayout(s, app::SettingsEffect::None);
}

// 设置 › 界面布局's 命令栏 row: 完整 / 并入 / 收起 (the place has its own row there).
void SetCommandMode(AppState& s, int mode) {
    app::AppPrefs& p = s.appPrefs;
    mode = std::clamp(mode, 0, 2);
    if (p.ui_command_mode == mode) return;
    p.ui_command_mode = mode;
    CommitUiLayout(s, app::SettingsEffect::None);
}

void SetLayoutSegment(AppState& s, ui::LayoutPanelSegment segment, int value) {
    app::AppPrefs& p = s.appPrefs;
    app::SettingsEffect effect = app::SettingsEffect::None;
    using G = ui::LayoutPanelSegment;
    switch (segment) {
    case G::Sidebar: {  // 左侧 / 右侧 dock it on that side; 浮起 / 隐藏 keep the side
        value = std::clamp(value, 0, 3);
        const int mode = value <= 1 ? 0 : value - 1;
        const int side = value <= 1 ? value : p.ui_sidebar_side;
        if (p.ui_sidebar_mode == mode && p.ui_sidebar_side == side) return;
        p.ui_sidebar_mode = mode;
        p.ui_sidebar_side = side;
        app::ForEachWindowSharingCore(s, [](AppState& window) { CloseSidebarPeek(window); });
        break;
    }
    case G::Commands: {  // 顶部 / 底部 show the full row there; 并入 / 收起 keep its place
        value = std::clamp(value, 0, 3);
        const int mode = value <= 1 ? 0 : value - 1;
        const int dock = value <= 1 ? value : p.ui_command_dock;
        if (p.ui_command_mode == mode && p.ui_command_dock == dock) return;
        p.ui_command_mode = mode;
        p.ui_command_dock = dock;
        break;
    }
    case G::Address:
        if (p.vertical_tabs || (value == 1 && p.ui_show_tabs) || p.ui_address_in_title == (value == 1)) return;
        p.ui_address_in_title = value == 1;
        break;
    case G::Density:  // the panel's 密度: toolbar row, list row and gap (SetLayoutSize saves and repaints)
        SetLayoutDensity(s, value);
        RefreshLayoutSurfaces(s);
        return;
    case G::DetailsDock: {
        // 关 hides the pane (its place is kept); picking a place asks to see it there.
        value = std::clamp(value, 0, 2);
        if (value == 0) {
            if (!s.showDetailsPanel) return;
            s.showDetailsPanel = false;
            s.renderer.SetDetailsPanelVisible(false, true);
            break;
        }
        const int dock = value - 1;
        const bool show = !s.showDetailsPanel;
        if (p.ui_details_dock == dock && !show) return;
        if (p.ui_details_dock != dock) s.detailsScroll = 0;
        p.ui_details_dock = dock;
        if (show) {
            s.showDetailsPanel = true;
            s.renderer.SetDetailsPanelVisible(true, true);
        }
        break;
    }
    case G::Panes: {
        // The window's layout, as the split menu's presets: no preference to save.
        static constexpr app::LayoutPreset kPanes[] = {
            app::LayoutPreset::Single, app::LayoutPreset::TwoVertical, app::LayoutPreset::TwoHorizontal};
        const app::LayoutPreset preset = kPanes[std::clamp(value, 0, 2)];
        if (LayoutOf(s) == preset) return;
        ApplyLayoutPreset(s, preset);
        RefreshLayoutSurfaces(s);
        return;
    }
    case G::ExtDock:  // as 设置 › 界面布局 › 扩展面板位置; a docked panel follows on the next pump
        value = std::clamp(value, 0, 1);
        if (p.ui_extension_dock == value) return;
        p.ui_extension_dock = value;
        break;
    case G::SidebarFull:
        if (p.ui_sidebar_full == (value == 1)) return;
        p.ui_sidebar_full = value == 1;
        break;
    case G::PanelCards:  // takes effect over a wallpaper (MainRenderer::DrawPanelCards)
        if (p.ui_panel_cards == (value == 1)) return;
        p.ui_panel_cards = value == 1;
        break;
    case G::AddressTitle:  // with the address in the title bar (MainRenderer::AddressTitleStyle)
        if (!p.ui_address_in_title || p.ui_show_tabs || p.vertical_tabs || p.ui_address_title == (value == 1)) return;
        p.ui_address_title = value == 1;
        break;
    case G::Favorites:  // the Ctrl+Shift+B switch (it saves and repaints)
        if (p.favorites_bar == (value == 1)) return;
        ToggleFavoritesBar(s);
        RefreshLayoutSurfaces(s);
        return;
    case G::Count: return;
    }
    CommitUiLayout(s, effect);
}
// Open folders in every window take prefs' default view (SwitchUiMode, 默认视图).
void ApplyDefaultViewEverywhere(AppState& s, bool keep_folder_overrides = false) {
    // The default view went to every folder: open folders take it now, as with
    // 应用到所有文件夹 (re-sorted where grouping turns on or off).
    const ui::ViewMode view = s.appPrefs.folder_views.Default();
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        std::vector<std::wstring> paths;
        ForEachPane(window, [&](app::Pane& pane) {
            app::Tab* tab = pane.ActiveTab();
            if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path) ||
                tab->view_mode == view ||
                (keep_folder_overrides && s.appPrefs.folder_views.Find(tab->current_path))) return;
            const int old_group = tab->EffectiveGroup();
            tab->view_mode = view;
            if (ui::IsZoomIconMode(view)) {
                tab->icon_dip = ui::NormalizeIconDip(view, 0.0f, window.scale);
                tab->wall = false;
            }
            ++tab->view_generation;
            tab->scroll_x = 0.0f;
            tab->scroll_y = 0.0f;
            if (tab->EffectiveGroup() != old_group &&
                std::find(paths.begin(), paths.end(), tab->current_path) == paths.end())
                paths.push_back(tab->current_path);
        });
        window.scrollTargetY = 0.0f;
        window.scrollAnimating = false;
        CloseSidebarPeek(window);
        for (const auto& path : paths) RefreshPath(window, path, RefreshReason::Explicit);
        ClampScroll(window);
    });
}

void SetDefaultView(AppState& s, int value) {
    const bool details = s.appPrefs.folder_views.Default() == ui::ViewMode::Details;
    if ((value == 0) == details) return;
    s.appPrefs.folder_views.ApplyToAll(value == 0 ? ui::ViewMode::Details : ui::ViewMode::MediumIcons);
    ApplyDefaultViewEverywhere(s);
    CommitUiLayout(s, app::SettingsEffect::ListStyle);
}

namespace {
// A 界面方案's default_view: "details", "icons" (medium) or "large-icons".
void SetDefaultViewMode(AppState& s, ui::ViewMode mode) {
    if (s.appPrefs.folder_views.Default() == mode) return;
    s.appPrefs.folder_views.ApplyToAll(mode);
    ApplyDefaultViewEverywhere(s);
    CommitUiLayout(s, app::SettingsEffect::ListStyle);
}
}  // namespace

// A press on a 标题栏按钮 row arms the settings menu drag (app_input follows
// the pointer, drops, or treats a release without travel as a click).
void ArmTitleButtonDrag(AppState& s, int row) {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(s.hwnd, &pt);
    const ui::WindowViewModel vm = BuildVm(s, false);
    const auto rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()), static_cast<float>(s.compositor.Height()));
    const float top = s.renderer.SettingsTitleRowTop(vm, rect, row);
    if (std::isnan(top)) return;
    s.settings.BeginMenuDrag(kSettingsTitleDragBase + row, static_cast<float>(pt.y), static_cast<float>(pt.y) - top);
    SetCapture(s.hwnd);
}

// 标题栏按钮 list on the settings page: 90 add a divider, 91 the mode's default
// set, 100 + row*4 + {0 show/hide, 1 press (drag), 3 remove a divider}.
void EditTitleButtons(AppState& s, int index) {
    auto buttons = app::ParseTitleButtons(s.appPrefs.ui_title_buttons);
    std::wstring spec;
    if (index == 90) {
        if (!buttons.empty() && buttons.back().Divider()) return;
        buttons.push_back({});
    } else if (index == 91) {
        spec = app::UiPreset(kUiModeIds[static_cast<size_t>(UiModeIndex(s.appPrefs))]).title_buttons;
    } else {
        const int row = (index - 100) / 4, op = (index - 100) % 4;
        if (index < 100 || row >= static_cast<int>(buttons.size())) return;
        const size_t i = static_cast<size_t>(row);
        if (op == 1) { ArmTitleButtonDrag(s, row); return; }
        if (op == 0 && !buttons[i].Divider()) buttons[i].shown = !buttons[i].shown;
        else if (op == 3 && buttons[i].Divider()) buttons.erase(buttons.begin() + static_cast<std::ptrdiff_t>(i));
        else return;
    }
    s.appPrefs.ui_title_buttons = spec.empty() ? app::FormatTitleButtons(buttons) : spec;
    CommitUiLayout(s, app::SettingsEffect::None);
}
}  // namespace

void MoveTitleButton(AppState& s, int from, int to) {
    auto buttons = app::ParseTitleButtons(s.appPrefs.ui_title_buttons);
    const int n = static_cast<int>(buttons.size());
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    auto held = buttons[static_cast<size_t>(from)];
    buttons.erase(buttons.begin() + from);
    buttons.insert(buttons.begin() + to, std::move(held));
    s.appPrefs.ui_title_buttons = app::FormatTitleButtons(buttons);
    CommitUiLayout(s, app::SettingsEffect::None);
}

void OpenTitleButtonSettings(AppState& s) {
    OpenSettingsTab(s, ui::kSettingsPageUiLayout);
    const auto vm = BuildVm(s, false);
    const float width = static_cast<float>(s.compositor.Width()), height = static_cast<float>(s.compositor.Height());
    s.settings.SetScroll(s.renderer.SettingsDestinationOffset(vm, static_cast<int>(l10n::StringId::UilSecTitle), width, height),
                         s.renderer.SettingsMaxScroll(vm, width, height));
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

void SwitchUiMode(AppState& s, int mode) {
    if (mode < 0 || mode > 2) return;
    app::ApplyUiPreset(s.appPrefs, kUiModeIds[mode]);
    ApplyDefaultViewEverywhere(s);
    CommitUiLayout(s, app::SettingsEffect::RowHeight | app::SettingsEffect::ListStyle);
}

namespace {
bool g_uil_show_profile = false;  // 设置 › 界面布局 › 方案内容 expanded
}  // namespace

// 界面方案: the starting point and every layout option, as JSON (app.json key
// names), plus what 编辑布局 edits beside them — 尺寸, the command row's
// buttons and the window's hidden sidebar groups — so a pack made from the
// sheet brings all of it back.
static std::wstring FormatUiProfile(const app::AppPrefs& p, bool columns, const wchar_t* panes,
                                    uint32_t sidebar_hidden) {
    auto b = [](bool v) { return std::wstring(v ? L"true" : L"false"); };
    std::wstring o = L"{\n  \"pulseUiProfile\": 1";
    o += L",\n  \"base\": \"" + p.ui_mode + L"\"";
    o += L",\n  \"ui_sidebar\": " + std::to_wstring(p.ui_sidebar_mode);
    o += L",\n  \"ui_sidebar_side\": " + std::to_wstring(p.ui_sidebar_side);
    o += L",\n  \"ui_sidebar_full\": " + b(p.ui_sidebar_full);
    o += L",\n  \"ui_panel_cards\": " + b(p.ui_panel_cards);
    o += L",\n  \"ui_address_title\": " + b(p.ui_address_title);
    o += L",\n  \"ui_details_dock\": " + std::to_wstring(p.ui_details_dock);
    o += L",\n  \"ui_extension_dock\": " + std::to_wstring(p.ui_extension_dock);
    o += L",\n  \"ui_sidebar_lite\": " + b(p.ui_sidebar_lite);
    o += L",\n  \"tray_hide_when_empty\": " + b(p.tray_hide_when_empty);
    o += L",\n  \"ui_tabs\": " + b(p.ui_show_tabs);
    o += L",\n  \"vertical_tabs\": " + b(p.vertical_tabs);
    o += L",\n  \"tab_layout\": " + std::to_wstring(p.tab_layout);
    o += L",\n  \"tab_max_rows\": " + std::to_wstring(p.tab_max_rows);
    o += L",\n  \"tab_overflow_list\": " + b(p.tab_overflow_list);
    o += L",\n  \"ui_address_in_title\": " + b(p.ui_address_in_title);
    o += L",\n  \"ui_commands\": " + std::to_wstring(p.ui_command_mode);
    o += L",\n  \"ui_command_dock\": " + std::to_wstring(p.ui_command_dock);
    o += L",\n  \"ui_toolbar_labels\": " + b(p.ui_toolbar_labels);
    o += L",\n  \"ui_selection_float\": " + b(p.ui_selection_float);
    o += L",\n  \"ui_status_bar\": " + b(p.ui_status_bar);
    o += L",\n  \"ui_rounded\": " + b(p.ui_radius > 0);
    o += L",\n  \"ui_radius\": " + std::to_wstring(p.ui_radius);
    const ui::ViewMode default_view = p.folder_views.Default();
    o += L",\n  \"default_view\": \"" + std::wstring(default_view == ui::ViewMode::Details ? L"details"
                                                    : default_view == ui::ViewMode::LargeIcons ? L"large-icons"
                                                                                               : L"icons") + L"\"";
    if (const auto group = p.folder_groups.Default()) {
        static constexpr const wchar_t* kGroupIds[] = {L"none", L"name", L"date", L"type", L"size"};
        const size_t index = static_cast<size_t>(*group);
        if (index < std::size(kGroupIds)) o += L",\n  \"default_group\": \"" + std::wstring(kGroupIds[index]) + L"\"";
    }
    o += L",\n  \"row_height\": " + std::to_wstring(p.row_height);
    o += L",\n  \"list_zebra_rows\": " + b(p.list_zebra_rows);
    o += L",\n  \"list_mtime_other_views\": " + b(p.list_mtime_other_views);
    o += L",\n  \"list_icon_folder_size\": " + b(p.list_icon_folder_size);
    o += L",\n  \"show_file_extensions\": " + b(p.show_file_extensions);
    o += L",\n  \"favorites_bar\": " + b(p.favorites_bar);
    o += L",\n  \"favorites_bar_icon_only\": " + b(p.favorites_bar_icon_only);
    o += L",\n  \"ui_font_scale\": " + std::to_wstring(p.ui_font_scale);
    o += L",\n  \"column_view\": " + b(columns);
    if (panes) o += L",\n  \"panes\": \"" + std::wstring(panes) + L"\"";
    o += L",\n  \"toolbar_show_sort\": " + b(p.toolbar_show_sort);
    o += L",\n  \"toolbar_show_filter\": " + b(p.toolbar_show_filter);
    o += L",\n  \"toolbar_show_group\": " + b(p.toolbar_show_group);
    o += L",\n  \"ui_title_buttons\": \"" + app::NormalizeTitleButtons(p.ui_title_buttons) + L"\"";
    o += L",\n  \"ui_status_items\": \"" + app::NormalizeStatusItems(p.ui_status_items) + L"\"";
    o += L",\n  \"sidebar_width\": " + std::to_wstring(p.sidebar_width);
    o += L",\n  \"ui_search_width\": " + std::to_wstring(p.ui_search_width);
    o += L",\n  \"ui_spacing\": " + std::to_wstring(p.ui_spacing);
    o += L",\n  \"ui_bar_height\": " + std::to_wstring(p.ui_bar_height);
    o += L",\n  \"toolbar_tools\": [";
    for (size_t i = 0; i < p.toolbar_tools.size(); ++i) {
        std::wstring escaped;
        pulse::json::Escape(p.toolbar_tools[i], escaped);
        o += (i > 0 ? L", \"" : L"\"") + escaped + L"\"";
    }
    o += L"]";
    o += L",\n  \"toolbar_tools_v\": " + std::to_wstring(app::kToolbarToolsVersion);
    o += L",\n  \"sidebar_hidden\": " + std::to_wstring(sidebar_hidden & app::kSidebarSectionMask);
    o += L",\n  \"sidebar_lite_shown\": " + std::to_wstring(app::LiteShownSections(sidebar_hidden));
    o += L"\n}";
    return o;
}

std::wstring BuildUiProfile(const AppState& s) {
    return FormatUiProfile(s.appPrefs, WindowColumnLayout(s), UiProfilePanesName(LayoutOf(s)), s.sidebarHiddenMask);
}

namespace {
const app::AppPrefs& FactoryThemeLayout() {
    static const app::AppPrefs defaults = [] {
        app::AppPrefs prefs;
        prefs.ApplyFirstRunLayout({}); // use the same defaults as a fresh profile
        return prefs;
    }();
    return defaults;
}
}

std::wstring BuildFactoryThemeLayoutProfile() {
    return FormatUiProfile(FactoryThemeLayout(), false, L"single", 0);
}

namespace {
void ExportUiProfile(AppState& s) {
    std::wstring file;
    if (!PickJsonFile(s.hwnd, true, L"Pulse-ui.json", file)) return;
    if (!pulse::WriteUtf8FileAtomic(file, BuildUiProfile(s) + L"\n")) MessageBeep(MB_ICONWARNING);
}

}  // namespace

// 编辑布局 › 导出为主题包 (concept v5): a declarative pack folder — no code —
// whose manifest.json carries the 界面方案 profile in contributes.layouts, so
// the manifest (the part a package signature covers) is the whole pack.
// 导入 reads it. Opens the folder when done.
std::wstring BuildUiPackManifest(const std::wstring& id, const std::wstring& name, const std::wstring& profile) {
    std::wstring escaped_name;
    pulse::json::Escape(name, escaped_name);
    std::wstring nested;  // the profile, indented under "profile"
    for (const wchar_t c : profile) {
        nested += c;
        if (c == L'\n') nested += L"      ";
    }
    std::wstring o = L"{\n  \"apiVersion\": 1";
    o += L",\n  \"id\": \"" + id + L"\"";
    o += L",\n  \"name\": \"" + escaped_name + L"\"";
    o += L",\n  \"showcase\": { \"version\": \"1.0.0\", \"category\": \"layout\" }";
    o += L",\n  \"contributes\": {\n    \"layouts\": [{\n      \"id\": \"main\",\n      \"name\": \"" + escaped_name +
         L"\",\n      \"profile\": " + nested + L"\n    }]\n  }\n}\n";
    return o;
}

namespace {
void ExportUiPack(AppState& s) {
    std::wstring parent;
    if (!PickFolder(s, parent, l10n::Get(l10n::StringId::UilExportPack).c_str(), L"theme_pack") || parent.empty()) return;
    SYSTEMTIME t{};
    GetLocalTime(&t);
    wchar_t stamp[32]{};
    swprintf_s(stamp, L"%04u%02u%02u-%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    const std::wstring name = l10n::Get(l10n::StringId::UilPackName);
    if (!parent.empty() && parent.back() != L'\\') parent += L'\\';
    std::wstring folder = parent + name;
    for (int n = 2; GetFileAttributesW(folder.c_str()) != INVALID_FILE_ATTRIBUTES && n < 100; ++n)
        folder = parent + name + L" (" + std::to_wstring(n) + L")";
    const bool ok = CreateDirectoryW(folder.c_str(), nullptr) &&
        pulse::WriteUtf8FileAtomic(folder + L"\\manifest.json",
                                   BuildUiPackManifest(std::wstring(L"user.layout-") + stamp, name, BuildUiProfile(s)));
    if (!ok) {
        MessageBoxW(s.hwnd, l10n::Get(l10n::StringId::UilExportPackFail).c_str(), L"Pulse", MB_OK | MB_ICONWARNING);
        return;
    }
    NavigateTo(s, folder);
}

}  // namespace

// A layout pack's manifest.json: the file its contributes.layouts entry names,
// inside the pack folder only (no "..", no drive, not rooted). The key is
// looked up after "layouts" so another entry's "path" is never taken.
std::wstring UiPackLayoutFile(const std::wstring& manifest_file, const std::wstring& manifest) {
    const size_t at = manifest.find(L"\"layouts\"");
    const auto slash = manifest_file.find_last_of(L"\\/");
    if (at == std::wstring::npos || slash == std::wstring::npos) return {};
    std::wstring rel = pulse::json::ExtractString(manifest.substr(at), L"path", L"");
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    if (rel.empty() || rel.find(L"..") != std::wstring::npos || rel.find(L':') != std::wstring::npos || rel[0] == L'\\')
        return {};
    return manifest_file.substr(0, slash + 1) + rel;
}

// The starting point a 界面方案 profile is based on, or empty when the text
// is not one.
std::wstring UiProfileBase(const std::wstring& text) {
    if (text.find(L"\"pulseUiProfile\"") == std::wstring::npos) return {};
    std::wstring base = pulse::json::ExtractString(text, L"base", L"");
    return app::IsUiModeId(base) ? base : std::wstring();
}

bool ReadUiProfileInto(app::AppPrefs& p, uint32_t& sidebar_hidden, const std::wstring& text) {
    namespace J = pulse::json;
    const std::wstring base = UiProfileBase(text);
    if (base.empty()) return false;
    p.ui_mode = base;
    p.ui_sidebar_mode = std::clamp(J::ExtractInt(text, L"ui_sidebar", p.ui_sidebar_mode), 0, 2);
    p.ui_sidebar_side = std::clamp(J::ExtractInt(text, L"ui_sidebar_side", p.ui_sidebar_side), 0, 1);
    p.ui_sidebar_full = J::ExtractBool(text, L"ui_sidebar_full", p.ui_sidebar_full);
    p.ui_panel_cards = J::ExtractBool(text, L"ui_panel_cards", p.ui_panel_cards);
    p.ui_address_title = J::ExtractBool(text, L"ui_address_title", p.ui_address_title);
    p.ui_details_dock = std::clamp(J::ExtractInt(text, L"ui_details_dock", p.ui_details_dock), 0, 1);
    p.ui_extension_dock = std::clamp(J::ExtractInt(text, L"ui_extension_dock", p.ui_extension_dock), 0, 1);
    p.ui_sidebar_lite = J::ExtractBool(text, L"ui_sidebar_lite", p.ui_sidebar_lite);
    p.tray_hide_when_empty = J::ExtractBool(text, L"tray_hide_when_empty", p.tray_hide_when_empty);
    p.ui_show_tabs = J::ExtractBool(text, L"ui_tabs", p.ui_show_tabs);
    p.vertical_tabs = J::ExtractBool(text, L"vertical_tabs", p.vertical_tabs);  // 竖排标签 (a pack's side tabs)
    p.tab_layout = std::clamp(J::ExtractInt(text, L"tab_layout", p.tab_layout), 0, 2);
    p.tab_max_rows = std::clamp(J::ExtractInt(text, L"tab_max_rows", p.tab_max_rows), 2, 4);
    p.tab_overflow_list = J::ExtractBool(text, L"tab_overflow_list", p.tab_overflow_list);
    p.ui_address_in_title = J::ExtractBool(text, L"ui_address_in_title", p.ui_address_in_title);
    p.ui_command_mode = std::clamp(J::ExtractInt(text, L"ui_commands", p.ui_command_mode), 0, 2);
    p.ui_command_dock = std::clamp(J::ExtractInt(text, L"ui_command_dock", p.ui_command_dock), 0, 1);
    p.ui_toolbar_labels = J::ExtractBool(text, L"ui_toolbar_labels", p.ui_toolbar_labels);
    p.ui_selection_float = J::ExtractBool(text, L"ui_selection_float", p.ui_selection_float);
    p.ui_status_bar = J::ExtractBool(text, L"ui_status_bar", p.ui_status_bar);
    // A pack from before ui_radius carries only ui_rounded (4 DIP).
    if (text.find(L"\"ui_radius\"") != std::wstring_view::npos)
        p.ui_radius = ui::SnapUiMetric(3, J::ExtractInt(text, L"ui_radius", p.ui_radius));
    else if (text.find(L"\"ui_rounded\"") != std::wstring_view::npos)
        p.ui_radius = J::ExtractBool(text, L"ui_rounded", p.ui_radius > 0) ? 4 : 0;
    p.row_height = std::clamp(J::ExtractInt(text, L"row_height", p.row_height), 20, 64);
    p.list_zebra_rows = J::ExtractBool(text, L"list_zebra_rows", p.list_zebra_rows);
    // 修改时间提示 outside Details (the marks on icons): a quiet pack turns them off.
    p.list_mtime_other_views = J::ExtractBool(text, L"list_mtime_other_views", p.list_mtime_other_views);
    // 图标视图's size line under folder names: Finder-like packs leave only the name.
    p.list_icon_folder_size = J::ExtractBool(text, L"list_icon_folder_size", p.list_icon_folder_size);
    p.show_file_extensions = J::ExtractBool(text, L"show_file_extensions", p.show_file_extensions);
    p.favorites_bar = J::ExtractBool(text, L"favorites_bar", p.favorites_bar);
    p.favorites_bar_icon_only = J::ExtractBool(text, L"favorites_bar_icon_only", p.favorites_bar_icon_only);
    p.toolbar_show_sort = J::ExtractBool(text, L"toolbar_show_sort", p.toolbar_show_sort);
    p.toolbar_show_filter = J::ExtractBool(text, L"toolbar_show_filter", p.toolbar_show_filter);
    p.toolbar_show_group = J::ExtractBool(text, L"toolbar_show_group", p.toolbar_show_group);
    p.ui_title_buttons = app::NormalizeTitleButtons(J::ExtractString(text, L"ui_title_buttons", p.ui_title_buttons));
    p.ui_status_items = app::NormalizeStatusItems(J::ExtractString(text, L"ui_status_items", p.ui_status_items));
    // 尺寸 and the spare areas: only what the profile carries (older ones have none).
    const auto has = [&text](const wchar_t* key) { return text.find(std::wstring(L"\"") + key + L"\"") != std::wstring::npos; };
    if (has(L"sidebar_width"))
        p.sidebar_width = std::clamp(J::ExtractInt(text, L"sidebar_width", p.sidebar_width),
                                     static_cast<int>(ui::kSidebarMinWidthDip), static_cast<int>(ui::kPanelWidthMaxDip));
    if (has(L"ui_search_width")) {
        const int width = J::ExtractInt(text, L"ui_search_width", p.ui_search_width);
        p.ui_search_width = width == 0 ? 0 : ui::SnapUiMetric(2, width);
    }
    if (has(L"ui_spacing")) p.ui_spacing = ui::SnapUiMetric(4, J::ExtractInt(text, L"ui_spacing", p.ui_spacing));
    if (has(L"ui_bar_height")) p.ui_bar_height = ui::SnapUiMetric(5, J::ExtractInt(text, L"ui_bar_height", p.ui_bar_height));
    if (has(L"ui_font_scale")) {
        // 界面字号's four sizes; anything else snaps to the nearest.
        static constexpr int kScales[] = {90, 100, 112, 125};
        const int want = J::ExtractInt(text, L"ui_font_scale", p.ui_font_scale);
        int best = kScales[0];
        for (const int v : kScales)
            if (std::abs(v - want) < std::abs(best - want)) best = v;
        p.ui_font_scale = best;
    }
    if (has(L"toolbar_tools")) {
        auto tools = app::NormalizeToolbarTools(J::ExtractStringArray(text, L"toolbar_tools"));
        if (J::ExtractInt(text, L"toolbar_tools_v", 1) < app::kToolbarToolsVersion) tools = app::UpgradeToolbarTools(tools);
        p.toolbar_tools = std::move(tools);
    }
    if (has(L"sidebar_hidden"))
        sidebar_hidden = app::SidebarVisibilityState(
            static_cast<uint32_t>(J::ExtractInt(text, L"sidebar_hidden", 0)),
            static_cast<uint32_t>(J::ExtractInt(text, L"sidebar_lite_shown", 0)));
    return true;
}

namespace {
// Each 界面布局 option's name, in app::UiLayoutKey order.
constexpr l10n::StringId kUiLayoutKeyNames[] = {l10n::StringId::LayoutRowSidebar, l10n::StringId::UilSidebarSide,
    l10n::StringId::UilDetailsDock, l10n::StringId::UilExtDock, l10n::StringId::UilSidebarFull, l10n::StringId::LayoutTglLite,
    l10n::StringId::LayoutTglTabs, l10n::StringId::LayoutRowAddress, l10n::StringId::LayoutRowCommands,
    l10n::StringId::UilCommandDock, l10n::StringId::UilToolbarLabels, l10n::StringId::LayoutTglStatus,
    l10n::StringId::LayoutTglTray, l10n::StringId::LayoutTglSelection, l10n::StringId::LayoutRowDensity, l10n::StringId::UilView,
    l10n::StringId::LayoutTglZebra, l10n::StringId::UilMinimalColumns, l10n::StringId::ListThumbnailBadges,
    l10n::StringId::UilSizeRadius, l10n::StringId::UilSecTitle, l10n::StringId::UilStatusItems,
    l10n::StringId::UilPanelCards, l10n::StringId::UilAddressTitle};
static_assert(std::size(kUiLayoutKeyNames) == static_cast<size_t>(app::kUiLayoutKeyCount));

// A profile's "panes": the split presets 界面 › 窗格 offers.
constexpr std::pair<const wchar_t*, app::LayoutPreset> kProfilePanes[] = {
    {L"single", app::LayoutPreset::Single},
    {L"two-vertical", app::LayoutPreset::TwoVertical},
    {L"two-horizontal", app::LayoutPreset::TwoHorizontal}};
}  // namespace

const wchar_t* UiProfilePanesName(app::LayoutPreset preset) {
    for (const auto& [name, value] : kProfilePanes)
        if (value == preset) return name;
    return nullptr;  // three, four or a free split: not a profile's
}

std::optional<app::LayoutPreset> UiProfilePanes(const std::wstring& text) {
    const std::wstring value = pulse::json::ExtractString(text, L"panes", L"");
    for (const auto& [name, preset] : kProfilePanes)
        if (value == name) return preset;
    return std::nullopt;
}

// A profile's "default_group": none / name / date / type / size; absent (or
// another value) leaves every folder's grouping alone.
std::optional<app::GroupBy> UiProfileGroup(const std::wstring& text) {
    const std::wstring group = pulse::json::ExtractString(text, L"default_group", L"");
    if (group == L"none") return app::GroupBy::None;
    if (group == L"name") return app::GroupBy::Name;
    if (group == L"date") return app::GroupBy::Date;
    if (group == L"type") return app::GroupBy::Type;
    if (group == L"size") return app::GroupBy::Size;
    return std::nullopt;
}

// A profile's "column_view": this window's folders as columns; absent leaves them alone.
std::optional<bool> UiProfileColumnView(const std::wstring& text) {
    if (text.find(L"\"column_view\"") == std::wstring::npos) return std::nullopt;
    return pulse::json::ExtractBool(text, L"column_view", false);
}

std::vector<std::wstring> UiProfileChangeNames(const AppState& s, const std::wstring& text) {
    app::AppPrefs after = s.appPrefs;
    uint32_t mask = s.sidebarHiddenMask;
    std::vector<std::wstring> names;
    if (!ReadUiProfileInto(after, mask, text)) return names;
    const app::UiLayout now = app::CurrentUiLayout(s.appPrefs), then = app::CurrentUiLayout(after);
    for (int key = 0; key < app::kUiLayoutKeyCount; ++key)
        if (app::UiLayoutKeyDiffers(now, then, static_cast<app::UiLayoutKey>(key)))
            names.push_back(l10n::Get(kUiLayoutKeyNames[static_cast<size_t>(key)]));
    // The keys beside the 界面 panel's rows, each named as 编辑布局 names it.
    const app::AppPrefs& p = s.appPrefs;
    const auto name_if = [&names](bool differs, l10n::StringId id) { if (differs) names.push_back(l10n::Get(id)); };
    name_if(p.ui_mode != after.ui_mode, l10n::StringId::UilSecStart);
    name_if(p.sidebar_width != after.sidebar_width, l10n::StringId::UilSizeSidebar);
    name_if(p.ui_search_width != after.ui_search_width, l10n::StringId::UilSizeSearch);
    name_if(p.ui_spacing != after.ui_spacing, l10n::StringId::UilSizeSpacing);
    name_if(p.ui_bar_height != after.ui_bar_height, l10n::StringId::UilSizeBar);
    name_if(p.toolbar_tools != after.toolbar_tools, l10n::StringId::UilSheetTools);
    name_if(p.vertical_tabs != after.vertical_tabs, l10n::StringId::UilVerticalTabs);
    name_if(p.list_mtime_other_views != after.list_mtime_other_views, l10n::StringId::ListMtimeHint);
    name_if(p.list_icon_folder_size != after.list_icon_folder_size, l10n::StringId::UilIconFolderSize);
    name_if(p.favorites_bar != after.favorites_bar || p.favorites_bar_icon_only != after.favorites_bar_icon_only,
            l10n::StringId::FavoritesBar);
    name_if(s.sidebarHiddenMask != mask, l10n::StringId::UilSidebarContent);
    name_if(p.ui_font_scale != after.ui_font_scale, l10n::StringId::SettingsUiFontSize);
    const auto columns = UiProfileColumnView(text);
    name_if(columns && *columns != WindowColumnLayout(s), l10n::StringId::ColumnLayout);
    const auto group = UiProfileGroup(text);
    name_if(group && p.folder_groups.Default() != group, l10n::StringId::ToolbarGroup);
    const auto panes = UiProfilePanes(text);
    name_if(panes && *panes != LayoutOf(s), l10n::StringId::LayoutRowPanes);
    return names;
}

int UiProfileChangeCount(const AppState& s, const std::wstring& text) {
    return static_cast<int>(UiProfileChangeNames(s, text).size());
}

void ApplyUiProfile(AppState& s, const std::wstring& text) {
    namespace J = pulse::json;
    app::AppPrefs& p = s.appPrefs;
    const int old_details_dock = p.ui_details_dock;
    const int old_font_scale = p.ui_font_scale;
    if (!ReadUiProfileInto(p, s.sidebarHiddenMask, text)) return;
    if (p.ui_details_dock != old_details_dock) s.detailsScroll = 0;  // the column's layout changes under the scroll
    if (!p.favorites_bar)  // as ToggleFavoritesBar: leaving the bar brings 收藏夹 back in the sidebar
        s.sidebarHiddenMask &= ~(1u << static_cast<int>(app::SidebarSectionId::Starred));
    app::ForEachWindowSharingCore(s, [&p](AppState& window) {
        window.renderer.SetFavoritesBar(FavoritesBarShown(window));
    });
    app::SettingsEffect effects = app::SettingsEffect::ListStyle | app::SettingsEffect::RowHeight |
                                  app::SettingsEffect::LayoutMetrics;
    if (p.ui_font_scale != old_font_scale) effects = effects | app::SettingsEffect::UiFontSize;
    CommitUiLayout(s, effects);
    const std::wstring view = J::ExtractString(text, L"default_view", L"");
    if (view == L"details" || view == L"icons") SetDefaultView(s, view == L"details" ? 0 : 1);
    else if (view == L"large-icons") SetDefaultViewMode(s, ui::ViewMode::LargeIcons);
    if (const auto group = UiProfileGroup(text)) {
        // As 分组 › 应用到所有文件夹 (ApplyGroupToAll): ApplyToAll also drops the
        // entry SetGroupBy writes, so this folder follows the default later.
        SetGroupBy(s, static_cast<int>(*group));
        s.appPrefs.folder_groups.ApplyToAll(*group);
        s.appPrefs.Save();
    }
    if (const auto columns = UiProfileColumnView(text)) SetWindowColumnLayout(s, *columns);
    // "panes": this window's split, as 界面 › 窗格 sets it; absent leaves the panes alone.
    if (const auto preset = UiProfilePanes(text); preset && LayoutOf(s) != *preset) {
        ApplyLayoutPreset(s, *preset);
        RefreshLayoutSurfaces(s);
    }
    app::ForEachWindowSharingCore(s, [](AppState& window) { InvalidateRect(window.hwnd, nullptr, FALSE); });
}

void ApplyFactoryThemeLayout(AppState& s) {
    const auto& defaults = FactoryThemeLayout();
    auto& p = s.appPrefs;
    p.ui_layout_source.clear();
    p.list_thumbnail_badges = defaults.list_thumbnail_badges;
    p.details_columns = defaults.details_columns;
    // Restore the default for folders, not unrelated folder-specific settings.
    const bool refresh_views = p.folder_views.Default() != defaults.folder_views.Default();
    p.folder_views.SetDefault(defaults.folder_views.Default());
    const bool refresh_groups = p.folder_groups.Default().has_value();
    p.folder_groups.ClearDefault();
    ApplyUiProfile(s, BuildFactoryThemeLayoutProfile());
    if (refresh_views) ApplyDefaultViewEverywhere(s, /*keep_folder_overrides=*/true);
    if (refresh_groups) {
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            std::vector<std::wstring> changed;
            ForEachPane(window, [&](app::Pane& pane) {
                auto* tab = pane.ActiveTab();
                if (!tab || tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return;
                const int group = static_cast<int>(p.folder_groups.Resolve(tab->current_path));
                if (tab->group_by == group) return;
                const int previous = tab->EffectiveGroup();
                tab->group_by = group;
                if (tab->EffectiveGroup() != previous) changed.push_back(tab->current_path);
            });
            for (const auto& path : changed) RefreshPath(window, path, RefreshReason::Explicit);
        });
    }
}

namespace {
void ImportUiProfile(AppState& s) {
    std::wstring file, text;
    if (!PickJsonFile(s.hwnd, false, nullptr, file)) return;
    if (!pulse::ReadUtf8File(file, text)) text.clear();
    // A layout pack's manifest.json: its first contributes.layouts profile, as
    // the extension host reads it; a pack from the first export names a file.
    if (text.find(L"\"contributes\"") != std::wstring::npos) {
        const auto parsed = extensions::ParseManifest(pulse::json::Utf8(text));
        if (parsed && !parsed.manifest->layouts.empty())
            text = pulse::json::Wide(parsed.manifest->layouts.front().profile);
        else if (std::wstring layout = UiPackLayoutFile(file, text); layout.empty() || !pulse::ReadUtf8File(layout, text))
            text.clear();
    }
    const std::wstring base = UiProfileBase(text);
    if (base.empty()) {
        MessageBoxW(s.hwnd, l10n::Get(l10n::StringId::UilPfImportBad).c_str(), L"Pulse", MB_OK | MB_ICONWARNING);
        return;
    }
    static constexpr l10n::StringId kNames[] = {l10n::StringId::SetupModeZen, l10n::StringId::SetupModeStandard, l10n::StringId::SetupModePro};
    std::wstring ask = l10n::Get(l10n::StringId::UilPfImportConfirm);
    if (const auto at = ask.find(L"{mode}"); at != std::wstring::npos)
        ask.replace(at, 6, l10n::Get(kNames[base == L"zen" ? 0 : base == L"standard" ? 1 : 2]));
    if (MessageBoxW(s.hwnd, ask.c_str(), L"Pulse", MB_OKCANCEL | MB_ICONQUESTION) != IDOK) return;
    ApplyUiProfile(s, text);
}
} // namespace

void HandleUiLayoutSetting(AppState& s, int index) {
    if (index == 4) { CloseSettings(s); return; }                // 回到文件夹看效果
    if (index == 5) { ShowToolbarCustomize(s, 0); return; }      // 自定义命令栏…
    if (index >= 30 && index < 36) {                             // 侧边栏内容 / 暂存入口 / 按钮文字
        app::AppPrefs& p = s.appPrefs;
        const bool first = index % 2 == 0;
        if (index < 32) p.ui_sidebar_lite = first;
        else if (index < 34) p.tray_hide_when_empty = !first;
        else p.ui_toolbar_labels = first;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 48 || index == 49) {                            // 侧边栏通顶: 关 / 开 (as 编辑布局's row)
        SetLayoutSegment(s, ui::LayoutPanelSegment::SidebarFull, index - 48);
        return;
    }
    if (index == 50 || index == 51) {                            // 面板做成卡片: 关 / 开 (as 编辑布局's row)
        SetLayoutSegment(s, ui::LayoutPanelSegment::PanelCards, index - 50);
        return;
    }
    if (index == 52 || index == 53) {                            // 标题式地址栏: 关 / 开 (as 编辑布局's row)
        SetLayoutSegment(s, ui::LayoutPanelSegment::AddressTitle, index - 52);
        return;
    }
    if (index == 40 || index == 41) {                            // 侧边栏位置: 左侧 / 右侧
        if (s.appPrefs.ui_sidebar_side == index - 40) return;
        s.appPrefs.ui_sidebar_side = index - 40;
        app::ForEachWindowSharingCore(s, [](AppState& window) { CloseSidebarPeek(window); });
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 42 || index == 43) {                            // 详情窗格位置: 右侧 / 底部
        if (s.appPrefs.ui_details_dock == index - 42) return;
        s.appPrefs.ui_details_dock = index - 42;
        s.detailsScroll = 0;  // the column's layout changes under the scroll
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 46 || index == 47) {                            // 命令栏位置: 顶部 / 底部
        if (s.appPrefs.ui_command_dock == index - 46) return;
        s.appPrefs.ui_command_dock = index - 46;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 44 || index == 45) {                            // 扩展面板位置: 右侧 / 底部
        // A docked panel follows on the next session pump (SyncHost asks for
        // ExtensionDockRect again).
        if (s.appPrefs.ui_extension_dock == index - 44) return;
        s.appPrefs.ui_extension_dock = index - 44;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index >= 36 && index < 40) {                             // 标签多时: 收进列表 / 单排滚动 / 多排×2
        app::AppPrefs& p = s.appPrefs;
        if (p.vertical_tabs) return;
        p.tab_overflow_list = index == 36;
        p.tab_layout = index == 36 ? 0 : index - 37;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index >= 310 && index < 313) {                           // 排序 / 筛选 / 分组
        bool& shown = index == 310 ? s.appPrefs.toolbar_show_sort : index == 311 ? s.appPrefs.toolbar_show_filter : s.appPrefs.toolbar_show_group;
        shown = !shown;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 60) { ExportUiProfile(s); return; }
    if (index == 61) { ImportUiProfile(s); return; }
    if (index == 62) { g_uil_show_profile = !g_uil_show_profile; InvalidateRect(s.hwnd, nullptr, FALSE); return; }
    if (index == 63) { app::CopyTextToClipboard(s.hwnd, BuildUiProfile(s)); return; }
    if (index >= 0 && index <= 2) { SwitchUiMode(s, index); return; }
    if (index == 3) { SwitchUiMode(s, UiModeIndex(s.appPrefs)); return; }  // 恢复为「X」
    if (index >= 10 && index < 25) {  // rows: 侧边栏, 命令栏, 地址栏, 行距, 默认视图
        const int row = (index - 10) / 3, value = (index - 10) % 3;
        if (row == 0) SetSidebarMode(s, value);
        else if (row == 1) SetCommandMode(s, value);
        else if (row == 3) {  // 行距 here is the list row alone (the panel's 密度 moves three sizes)
            s.appPrefs.row_height = app::RowHeightOfDensity(value);
            CommitUiLayout(s, app::SettingsEffect::RowHeight);
        } else if (row < 4) SetLayoutSegment(s, static_cast<ui::LayoutPanelSegment>(row), value);
        else SetDefaultView(s, value);
        return;
    }
    if (index >= 300 && index < 300 + ui::kLayoutPanelToggleCount) {
        FlipLayoutToggle(s, static_cast<ui::LayoutPanelToggle>(index - 300));
        return;
    }
    if (index == 300 + ui::kLayoutPanelToggleCount) {  // 按钮文字
        s.appPrefs.ui_toolbar_labels = !s.appPrefs.ui_toolbar_labels;
        CommitUiLayout(s, app::SettingsEffect::None);
        return;
    }
    if (index == 90 || index == 91 || (index >= 100 && index < 100 + 4 * 12)) EditTitleButtons(s, index);
}

void FillUiLayoutSettingsVm(const AppState& s, ui::WindowViewModel& vm) {
    if (s.settings.page() != ui::kSettingsPageUiLayout) return;
    const app::AppPrefs& p = s.appPrefs;
    const ui::LayoutPanelState st = LayoutPanelStateOf(s);
    vm.settings_uil_mode = st.mode;
    for (int i = 0; i < ui::kLayoutPanelToggleCount; ++i) vm.settings_uil_toggle[static_cast<size_t>(i)] = st.toggles[static_cast<size_t>(i)];
    vm.settings_uil_toggle[8] = p.ui_toolbar_labels;
    // The page's rows: 侧边栏 (固定 / 浮起 / 隐藏), 命令栏, 地址栏, 行距, 默认视图.
    vm.settings_uil_seg[0] = std::clamp(p.ui_sidebar_mode, 0, 2);
    for (int i = 1; i < 4; ++i) vm.settings_uil_seg[static_cast<size_t>(i)] = st.segments[static_cast<size_t>(i)];
    vm.settings_uil_seg[1] = std::clamp(p.ui_command_mode, 0, 2);  // the panel's row folds in the place
    vm.settings_uil_seg[3] = app::DensityOfRowHeight(p.row_height);  // 行距 is the list row alone here
    vm.settings_uil_cmd_dock = std::clamp(p.ui_command_dock, 0, 1);
    vm.settings_uil_full = p.ui_sidebar_full ? 1 : 0;
    vm.settings_uil_cards = p.ui_panel_cards ? 1 : 0;
    vm.settings_uil_addr_title = p.ui_address_title ? 1 : 0;
    vm.settings_uil_addr_title_on = p.ui_address_in_title && !p.ui_show_tabs && !p.vertical_tabs;
    vm.settings_uil_sidebar_w = p.sidebar_width;
    vm.settings_uil_search_w = p.ui_search_width;
    vm.settings_uil_seg[4] = p.folder_views.Default() == ui::ViewMode::Details ? 0 : 1;
    vm.settings_uil_side = std::clamp(p.ui_sidebar_side, 0, 1);
    vm.settings_uil_details = std::clamp(p.ui_details_dock, 0, 1);
    vm.settings_uil_ext_dock = std::clamp(p.ui_extension_dock, 0, 1);
    using I = l10n::StringId;
    vm.settings_uil_diff.clear();
    for (const auto key : app::UiLayoutDiff(p)) vm.settings_uil_diff.push_back(static_cast<int>(kUiLayoutKeyNames[static_cast<size_t>(key)]));
    vm.settings_uil_title.clear();
    bool settings_shown = false, layout_shown = false;
    for (const auto& b : app::ParseTitleButtons(p.ui_title_buttons)) {
        int kind = -1;
        for (size_t k = 0; k < app::kTitleButtonIds.size(); ++k) if (b.id == app::kTitleButtonIds[k]) kind = static_cast<int>(k);
        vm.settings_uil_title.push_back({kind, b.shown});
        if (kind == 1) layout_shown = b.shown;
        if (kind == 2) settings_shown = b.shown;
    }
    vm.settings_uil_title_warn = !settings_shown && !layout_shown;
    if (s.settings.menu_drag_live() && s.settings.menu_drag_item() >= kSettingsTitleDragBase &&
        s.settings.menu_drag_item() < app::kPinnedSettingDragBase) {
        vm.settings_uil_title_drag = s.settings.menu_drag_item() - kSettingsTitleDragBase;
        vm.settings_uil_title_drag_pos = s.settings.menu_drag_pos();
        vm.settings_uil_title_drag_grab = s.settings.menu_drag_grab();
    }
    vm.settings_uil_title_default = app::NormalizeTitleButtons(p.ui_title_buttons) ==
        app::UiPreset(kUiModeIds[static_cast<size_t>(st.mode)]).title_buttons;
    vm.settings_uil_tb_shown = {p.toolbar_show_sort, p.toolbar_show_filter, p.toolbar_show_group};
    vm.settings_uil_show_profile = g_uil_show_profile;
    vm.settings_uil_profile = g_uil_show_profile ? BuildUiProfile(s) : std::wstring();
}

ui::LayoutPanelState LayoutPanelStateFor(const AppState& s) {
    return LayoutPanelStateOf(s);
}

void ChooseLayoutPanelSegment(AppState& s, ui::LayoutPanelSegment segment, int value) {
    SetLayoutSegment(s, segment, value);
}

void ToggleLayoutPanel(AppState& s, const POINT* anchor) {
    if (!s.layoutPanel) s.layoutPanel = std::make_unique<ui::LayoutPanel>();
    if (s.layoutPanel->IsOpen()) {
        s.layoutPanel->Hide();
        return;
    }
    // The click on 界面 that took the activation away has just closed it.
    if (anchor && GetTickCount64() - s.layoutPanel->LastHideTick() < 300) return;
    POINT at{};
    if (anchor) {
        at = *anchor;
    } else {
        // mockup .fly: right 96, under the title bar.
        RECT client{};
        GetClientRect(s.hwnd, &client);
        at = {client.right - static_cast<LONG>(96.0f * s.scale),
              static_cast<LONG>(s.renderer.TitleBarHeight() + 4.0f * s.scale)};
        ClientToScreen(s.hwnd, &at);
    }
    ui::LayoutPanelCallbacks cb;
    cb.on_preset = [&s](int mode) { SwitchUiMode(s, mode); };
    cb.on_restore_base = [&s] { RestoreLayoutBase(s); };
    cb.on_chip = [&s](int chip) {
        const auto sources = AvailableLayoutSources(s);
        if (chip >= 0 && chip < static_cast<int>(sources.size())) ApplyLayoutSource(s, sources[static_cast<size_t>(chip)].key);
    };
    cb.on_save_layout = [&s] { SaveCurrentLayout(s); };
    cb.on_toggle = [&s](ui::LayoutPanelToggle t) { FlipLayoutToggle(s, t); };
    cb.on_segment = [&s](ui::LayoutPanelSegment g, int v) { SetLayoutSegment(s, g, v); };
    cb.on_restore = [&s](ui::LayoutPart part) { RestoreLayoutPart(s, part); };  // 隐藏的区块: 标签页 / 状态栏
    cb.on_more_settings = [&s] { OpenSettingsTab(s, ui::kSettingsPageUiLayout); };
    cb.on_closed = [hwnd = s.hwnd] { if (IsWindow(hwnd)) InvalidateRect(hwnd, nullptr, FALSE); };
    cb.on_edit = [&s] { if (!s.layoutSheet || !s.layoutSheet->IsOpen()) ToggleLayoutSheet(s); };
    s.layoutPanel->Show(s.hwnd, at, s.darkMode, s.accentColor, LayoutPanelStateOf(s), std::move(cb));
}

// ---- 编辑布局 sheet ----
RECT LayoutSheetBounds(const AppState& s) {
    RECT client{};
    if (s.hwnd) GetClientRect(s.hwnd, &client);
    const float sc = s.scale > 0.0f ? s.scale : 1.0f;
    const LONG gap = static_cast<LONG>(std::lround(8.0f * sc));
    const LONG width = (std::min)(static_cast<LONG>(std::lround(330.0f * sc)), (std::max)(1L, client.right - 2 * gap));
    const LONG top = static_cast<LONG>(std::lround(s.renderer.TitleBarHeight())) + gap;
    const LONG bottom = (std::max)(top + static_cast<LONG>(std::lround(160.0f * sc)), client.bottom - gap);
    // v5 .esheet: on the side away from the sidebar, so the sidebar stays in view.
    const bool on_left = s.appPrefs.ui_sidebar_side == 1;
    const LONG left = on_left ? client.left + gap : client.right - gap - width;
    return RECT{left, top, left + width, bottom};
}

static RECT LayoutSheetScreenBounds(const AppState& s) {
    RECT rc = LayoutSheetBounds(s);
    POINT a{rc.left, rc.top}, b{rc.right, rc.bottom};
    ClientToScreen(s.hwnd, &a);
    ClientToScreen(s.hwnd, &b);
    return RECT{a.x, a.y, b.x, b.y};
}

void PlaceLayoutSheet(AppState& s) {
    if (!s.layoutSheet || !s.layoutSheet->IsOpen() || !s.hwnd || IsIconic(s.hwnd)) return;
    s.layoutSheet->MoveSheet(LayoutSheetScreenBounds(s));
}

void RefreshLayoutSurfaces(AppState& s) {
    const bool panel = s.layoutPanel && s.layoutPanel->IsOpen();
    const bool sheet = s.layoutSheet && s.layoutSheet->IsOpen();
    if (!panel && !sheet) return;
    const ui::LayoutPanelState st = LayoutPanelStateOf(s);
    if (panel) s.layoutPanel->Update(st, s.darkMode, s.accentColor);
    if (sheet) {
        s.layoutSheet->Update(st, s.darkMode, s.accentColor);
        PlaceLayoutSheet(s);  // the sidebar may have changed sides
    }
}

void SetLayoutSize(AppState& s, int metric, int value, bool done) {
    app::AppPrefs& p = s.appPrefs;
    const int k = std::clamp(metric, 0, ui::kUiMetricCount - 1);
    value = ui::SnapUiMetric(k, value);
    int* const targets[ui::kUiMetricCount] = {&p.sidebar_width, &p.row_height, &p.ui_search_width, &p.ui_radius,
                                              &p.ui_spacing, &p.ui_bar_height};
    int& target = *targets[k];
    if (target != value) {
        target = value;
        const app::SettingsEffect effect = k == 1 ? app::SettingsEffect::RowHeight : app::SettingsEffect::LayoutMetrics;
        app::ForEachWindowSharingCore(s, [&](AppState& window) {
            ApplySettingsEffects(window, effect);
            InvalidateRect(window.hwnd, nullptr, FALSE);
        });
        RefreshLayoutSurfaces(s);
    }
    if (done && !s.isolatedTest) p.Save();
}

void RestoreLayoutPart(AppState& s, ui::LayoutPart part) {
    const app::AppPrefs& p = s.appPrefs;
    using G = ui::LayoutPanelSegment;
    using T = ui::LayoutPanelToggle;
    switch (part) {
    case ui::LayoutPart::Sidebar: SetLayoutSegment(s, G::Sidebar, std::clamp(p.ui_sidebar_side, 0, 1)); break;
    case ui::LayoutPart::Tabs: if (!p.ui_show_tabs) FlipLayoutToggle(s, T::Tabs); break;
    case ui::LayoutPart::Commands: SetLayoutSegment(s, G::Commands, std::clamp(p.ui_command_dock, 0, 1)); break;
    case ui::LayoutPart::Details: SetLayoutSegment(s, G::DetailsDock, std::clamp(p.ui_details_dock, 0, 1) + 1); break;
    case ui::LayoutPart::StatusBar: if (!p.ui_status_bar) FlipLayoutToggle(s, T::StatusBar); break;
    case ui::LayoutPart::Count: break;
    }
}

void PinLayoutTool(AppState& s, int tool) {
    if (tool < 0 || static_cast<size_t>(tool) >= app::kToolbarToolCount) return;
    const std::wstring id(app::kToolbarToolIds[static_cast<size_t>(tool)]);
    if (ToolbarToolPinned(s, id)) return;
    s.appPrefs.toolbar_tools.push_back(id);  // at the end of the row, as 自定义工具栏 adds one
    if (!s.isolatedTest) s.appPrefs.Save();
    app::ForEachWindowSharingCore(s, [](AppState& window) { InvalidateRect(window.hwnd, nullptr, FALSE); });
    RefreshLayoutSurfaces(s);
}

void ShowLayoutTitleButton(AppState& s, int kind) {
    if (kind < 0 || static_cast<size_t>(kind) >= app::kTitleButtonIds.size()) return;
    auto buttons = app::ParseTitleButtons(s.appPrefs.ui_title_buttons);
    bool changed = false;
    for (auto& b : buttons)
        if (b.id == app::kTitleButtonIds[static_cast<size_t>(kind)] && !b.shown) b.shown = changed = true;
    if (!changed) return;
    s.appPrefs.ui_title_buttons = app::FormatTitleButtons(buttons);  // in its saved place
    CommitUiLayout(s, app::SettingsEffect::None);
    app::ForEachWindowSharingCore(s, [](AppState& window) { InvalidateRect(window.hwnd, nullptr, FALSE); });
}

void ShowLayoutSidebarSection(AppState& s, int section) {
    if (section < 0 || section >= app::kSidebarSectionCount ||
        ((app::EffectiveSidebarHidden(s.sidebarHiddenMask, s.appPrefs.ui_sidebar_lite) >> section) & 1u) == 0) return;
    ToggleSidebarSection(s, section);  // the mask is per id, so it comes back in its place
    InvalidateRect(s.hwnd, nullptr, FALSE);
    RefreshLayoutSurfaces(s);
}

void ToggleStatusItem(AppState& s, int item) {
    if (item < 0 || !StatusItemAvailable(static_cast<size_t>(item))) return;
    s.appPrefs.ui_status_items = app::WithStatusItemsHidden(
        s.appPrefs.ui_status_items, app::StatusItemsHiddenMask(s.appPrefs.ui_status_items) ^ (1u << item));
    CommitUiLayout(s, app::SettingsEffect::None);
    app::ForEachWindowSharingCore(s, [](AppState& window) { InvalidateRect(window.hwnd, nullptr, FALSE); });
}

void ShowLayoutStatusItem(AppState& s, int item) {
    if (item < 0 || static_cast<size_t>(item) >= app::kStatusItemIds.size()) return;
    if (((app::StatusItemsHiddenMask(s.appPrefs.ui_status_items) >> item) & 1u) == 0) return;
    ToggleStatusItem(s, item);
}

void ShowStatusBarMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    constexpr int kItemBase = 1, kHideBar = 100;
    const uint32_t hidden = app::StatusItemsHiddenMask(s.appPrefs.ui_status_items);
    std::vector<ui::FluentMenuItem> items;
    for (size_t k = 0; k < app::kStatusItemIds.size(); ++k) {
        if (!StatusItemAvailable(k)) continue;
        ui::FluentMenuItem item;
        item.command = kItemBase + static_cast<int>(k);
        item.text = StatusItemName(static_cast<int>(k));
        item.checked = ((hidden >> k) & 1u) == 0;
        if (item.checked) item.glyph = L"\xE73E";  // TrackPopup paints a check as a glyph
        items.push_back(std::move(item));
    }
    items.back().separator_after = true;
    ui::FluentMenuItem hide;
    hide.command = kHideBar;
    hide.text = l10n::Get(l10n::StringId::UilStHideBar);
    items.push_back(std::move(hide));
    s.tooltipText.clear();
    s.hoverSince = 0;
    s.hoverRegion = 0;
    s.menu->SetTheme(s.darkMode, s.accentColor);
    const int cmd = s.menu->TrackPopup(screen_pt, std::move(items));
    if (cmd >= kItemBase && cmd < kItemBase + static_cast<int>(app::kStatusItemIds.size()))
        ToggleStatusItem(s, cmd - kItemBase);
    else if (cmd == kHideBar && s.appPrefs.ui_status_bar)
        FlipLayoutToggle(s, ui::LayoutPanelToggle::StatusBar);
}

void ToggleLayoutSheet(AppState& s) {
    if (!s.layoutSheet) s.layoutSheet = std::make_unique<ui::LayoutPanel>();
    if (s.layoutSheet->IsOpen()) {
        s.layoutSheet->Hide();
        return;
    }
    if (s.layoutPanel && s.layoutPanel->IsOpen()) s.layoutPanel->Hide();
    ui::LayoutPanelCallbacks cb;
    cb.on_preset = [&s](int mode) { SwitchUiMode(s, mode); RefreshLayoutSurfaces(s); };
    cb.on_restore_base = [&s] { RestoreLayoutBase(s); };
    cb.on_toggle = [&s](ui::LayoutPanelToggle t) { FlipLayoutToggle(s, t); };
    cb.on_segment = [&s](ui::LayoutPanelSegment g, int v) { SetLayoutSegment(s, g, v); };
    cb.on_size = [&s](int metric, int value, bool done) { SetLayoutSize(s, metric, value, done); };
    cb.on_restore = [&s](ui::LayoutPart part) { RestoreLayoutPart(s, part); };
    cb.on_pin_tool = [&s](int tool) { PinLayoutTool(s, tool); };
    cb.on_all_tools = [&s] { ShowToolbarCustomize(s, 0); };
    cb.on_show_title = [&s](int kind) { ShowLayoutTitleButton(s, kind); };
    cb.on_show_section = [&s](int section) { ShowLayoutSidebarSection(s, section); };
    cb.on_show_status = [&s](int item) { ShowLayoutStatusItem(s, item); };
    cb.on_export_pack = [&s] { ExportUiPack(s); };
    cb.on_closed = [hwnd = s.hwnd] { if (IsWindow(hwnd)) InvalidateRect(hwnd, nullptr, FALSE); };
    s.layoutSheet->ShowSheet(s.hwnd, LayoutSheetScreenBounds(s), s.darkMode, s.accentColor, LayoutPanelStateOf(s),
                             std::move(cb));
}

// 左上角收起图标的右键菜单：侧栏左侧 / 右侧 / 浮起 / 隐藏，
// 侧边栏通顶、显示产品图标和竖排标签。
void ShowSidebarToggleMenu(AppState& s, POINT screen_pt) {
    if (!EnsureMenu(s)) return;
    enum : int { kLeft = 35404, kRight, kFloating, kHidden, kSidebarFull, kVerticalTabs, kTitleBrand };
    std::vector<ui::FluentMenuItem> items;
    const auto check = [&items](int command, l10n::StringId text, bool on, bool enabled = true) {
        ui::FluentMenuItem item;
        item.command = command;
        item.text = l10n::Get(text);
        item.checked = on;
        item.enabled = enabled;
        // The menu has one check column: current choice or enabled toggle both
        // use the same left glyph (no radio dot, switch or second indicator).
        if (on) item.glyph = L"\xE73E";
        items.push_back(std::move(item));
    };
    check(kLeft, l10n::StringId::SidebarMenuLeft, s.appPrefs.ui_sidebar_mode == 0 && s.appPrefs.ui_sidebar_side == 0);
    check(kRight, l10n::StringId::SidebarMenuRight, s.appPrefs.ui_sidebar_mode == 0 && s.appPrefs.ui_sidebar_side == 1);
    check(kFloating, l10n::StringId::LayoutSegFloating, s.appPrefs.ui_sidebar_mode == 1);
    check(kHidden, l10n::StringId::LayoutSegHidden, s.appPrefs.ui_sidebar_mode == 2);
    items.back().separator_after = true;
    check(kSidebarFull, l10n::StringId::UilSidebarFull, s.appPrefs.ui_sidebar_full,
          s.appPrefs.ui_sidebar_mode == 0);
    check(kTitleBrand, l10n::StringId::SettingsTitleBrand, s.appPrefs.ui_show_title_brand);
    check(kVerticalTabs, l10n::StringId::SettingsVerticalTabs, s.appPrefs.vertical_tabs);

    const int command = s.menu->TrackPopup(screen_pt, std::move(items));
    if (command == kLeft || command == kRight) {
        SetLayoutSegment(s, ui::LayoutPanelSegment::Sidebar, command == kRight ? 1 : 0);
        return;
    }
    if (command == kFloating || command == kHidden) {
        SetSidebarMode(s, command == kFloating ? 1 : 2);
        return;
    }
    if (command == kSidebarFull) {
        SetLayoutSegment(s, ui::LayoutPanelSegment::SidebarFull, s.appPrefs.ui_sidebar_full ? 0 : 1);
        return;
    }
    if (command == kVerticalTabs) s.appPrefs.vertical_tabs = !s.appPrefs.vertical_tabs;
    else if (command == kTitleBrand) s.appPrefs.ui_show_title_brand = !s.appPrefs.ui_show_title_brand;
    else return;
    CommitUiLayout(s, app::SettingsEffect::None);
}

} // namespace pulse
