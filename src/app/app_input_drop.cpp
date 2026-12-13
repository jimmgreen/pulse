// app_input_drop.cpp — drop targets, drop execution, edge scroll while
// dragging, and dragging files out (split from app_input.cpp).
#include "../ui/settings_page_ids.h"
#include "../ops/portable_transfer_policy.h"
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
#include "cloud_roots.h"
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
#include "../ui/bandizip_fast_drop.h"
#include "../ui/seven_zip_target_drop.h"
#include "../common/archiver_temp.h"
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
#include <new>
#include <thread>
#include <unordered_set>
#include <utility>
#include "extensions/statusbar_registry.h"


using namespace pulse;

namespace pulse {

// 滚动到最后一项之后: the panes a drag scrolled remember where it found them;
// once it moves on without dropping there, they glide back.
static void ForgetDropScroll(app::Tab& tab) {
    tab.drop_scroll_home = -1.0f;
    tab.drop_scroll_home_path.clear();
    tab.drop_scroll_returning = false;
}

static void ReturnDropScroll(AppState& s, const app::Tab* keep) {
    bool started = false;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || tab == keep || tab->drop_scroll_home < 0.0f || tab->drop_scroll_returning) return;
        // It went into another folder meanwhile (spring-open): nothing to return to.
        if (tab->current_path != tab->drop_scroll_home_path) { ForgetDropScroll(*tab); return; }
        tab->drop_scroll_returning = true;
        started = true;
    });
    if (!started) return;
    if (!s.dropScrollReturning) s.dropScrollReturnLast = std::chrono::steady_clock::now();
    s.dropScrollReturning = true;
    if (s.framePump.Running()) s.framePump.Arm();
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
}

void ReturnDropScrolls(AppState& s) { ReturnDropScroll(s, nullptr); }

bool TickDropScrollReturn(AppState& s) {
    if (!s.dropScrollReturning) return false;
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::clamp(
        std::chrono::duration<double, std::milli>(now - s.dropScrollReturnLast).count(), 0.0, 50.0);
    s.dropScrollReturnLast = now;
    // The same response as wheel scrolling (UpdateSmoothScroll).
    const float response = ui::motion::SystemAnimationsEnabled()
        ? 1.0f - static_cast<float>(std::exp(-elapsed / AppState::kScrollResponseMs)) : 1.0f;
    bool moving = false;
    bool focused_done = false;
    ForEachPane(s, [&](app::Pane& pane) {
        app::Tab* tab = pane.ActiveTab();
        if (!tab || !tab->drop_scroll_returning) return;
        if (tab->current_path != tab->drop_scroll_home_path) { ForgetDropScroll(*tab); return; }
        const float remaining = tab->drop_scroll_home - tab->scroll_y;
        if (std::abs(remaining) <= 0.35f || response >= 1.0f) {
            tab->scroll_y = tab->drop_scroll_home;
            ForgetDropScroll(*tab);
            if (&pane == s.pane) focused_done = true;
        } else {
            tab->scroll_y += remaining * response;
            moving = true;
        }
        if (&pane == s.pane) {
            CancelScrollAnimation(s);
            s.scrollTargetY = tab->scroll_y;
        }
    });
    s.dropScrollReturning = moving;
    // Back home: the list may have shrunk meanwhile.
    if (focused_done) ClampScroll(s);
    if (s.hwnd) InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

// A drop keeps the place of the pane it lands in; the others glide back.
static void SettleDropScroll(AppState& s, POINT point) {
    app::Tab* keep = nullptr;
    const auto vm = BuildVm(s, false);
    const auto bounds = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                  static_cast<float>(s.compositor.Height()));
    const auto hit = s.renderer.HitTest(vm, bounds, static_cast<float>(point.x),
                                      static_cast<float>(point.y));
    if (hit.pane_index >= 0 && hit.pane_index < static_cast<int>(vm.pane_slots.size())) {
        if (app::Pane* pane = PaneAtSlot(s, hit.pane_index)) keep = pane->ActiveTab();
    }
    if (keep) ForgetDropScroll(*keep);
    ReturnDropScroll(s, keep);
}

bool TickDropEdgeScroll(AppState& s, POINT point) {
    const auto vm = BuildVm(s, false);
    const auto bounds = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                  static_cast<float>(s.compositor.Height()));
    const auto hit = s.renderer.HitTest(vm, bounds, static_cast<float>(point.x),
                                      static_cast<float>(point.y));
    const int index = hit.pane_index;
    const bool on_pane = index >= 0 && index < static_cast<int>(vm.pane_slots.size());
    app::Pane* pane = on_pane ? PaneAtSlot(s, index) : nullptr;
    app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
    // Panes this drag scrolled and has left go back to where it found them.
    ReturnDropScroll(s, tab);
    if (!tab) return false;
    const auto& slot = vm.pane_slots[static_cast<size_t>(index)];
    auto list = s.renderer.PaneListRect(slot.pane, slot.rect);
    list.top = s.renderer.StickyTreeRows(slot.pane, list).Bottom();
    if (point.x < list.left || point.x >= list.right ||
        point.y < list.top || point.y >= list.bottom) return false;
    // List mode flows into horizontal columns; all other lists scroll vertically.
    const bool horizontal = slot.pane.view_mode == ui::ViewMode::List;
    const float start = horizontal ? list.left : list.top;
    const float end = horizontal ? list.right : list.bottom;
    const float position = static_cast<float>(horizontal ? point.x : point.y);
    const float edge = std::min(32.0f * s.scale, (end - start) * 0.25f);
    if (edge <= 0.0f) return false;
    float penetration = 0.0f;
    if (position < start + edge) penetration = -(start + edge - position) / edge;
    else if (position > end - edge) penetration = (position - end + edge) / edge;
    if (penetration == 0.0f) return false;
    // 滚动到最后一项之后: past the last row the blank room below it opens up.
    const float maximum = horizontal ? s.renderer.MaxScrollXForPane(slot.pane, slot.rect)
                                     : s.renderer.MaxScrollForPane(slot.pane, slot.rect) +
                                       s.renderer.ScrollPastEndForPane(slot.pane, slot.rect);
    float& offset = horizontal ? tab->scroll_x : tab->scroll_y;
    const float step = std::copysign((4.0f + 20.0f * std::abs(penetration)) * s.scale, penetration);
    const float next = std::clamp(offset + step, 0.0f, maximum);
    if (next == offset) return false;
    if (pane == s.pane) CancelScrollAnimation(s);
    if (!horizontal && s.appPrefs.list_scroll_past_end) {
        if (tab->drop_scroll_home < 0.0f) {
            tab->drop_scroll_home = offset;
            tab->drop_scroll_home_path = tab->current_path;
        }
        tab->drop_scroll_returning = false;  // back over it: it scrolls again
    }
    offset = next;
    if (pane == s.pane) {
        s.scrollTargetX = tab->scroll_x;
        s.scrollTargetY = tab->scroll_y;
        MaybePrefetchSearchPage(s);
    }
    // A moving row must not spring-open underneath a stationary pointer.
    s.springRow = -1;
    s.springStart = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return true;
}

static std::unordered_map<std::wstring, DWORD> g_drag_attr_cache;
static bool g_drag_temp_dirs_cached = false;
static std::wstring g_drag_temp_dir;
static std::wstring g_drag_raw_temp_dir;
static std::wstring g_drag_stage_root;

// Pulse's own drag-out is running (StartDragOut): its sources are never an
// archive manager's temporary extraction (#55).
static bool g_internal_drag = false;

// Resolves directory/existence attributes for a dragged source without spamming
// GetFileAttributesW on every DragOver pixel over mechanical HDDs. Checks open
// Pulse window snapshots in memory first, then falls back to a per-drag cache.
static DWORD DragSourceAttrs(AppState& s, const std::wstring& path) {
    if (path.empty()) return INVALID_FILE_ATTRIBUTES;
    const std::wstring key = path::FoldedKey(path);
    if (const auto it = g_drag_attr_cache.find(key); it != g_drag_attr_cache.end())
        return it->second;
    DWORD found = INVALID_FILE_ATTRIBUTES;
    bool hit = false;
    app::ForEachWindowSharingCore(s, [&](AppState& window) {
        if (hit) return;
        ForEachPane(window, [&](app::Pane& pane) {
            if (hit) return;
            const app::Tab* tab = pane.ActiveTab();
            if (!tab || !tab->snapshot || fs::IsVirtualPath(tab->current_path)) return;
            const size_t slash = path.find_last_of(L"\\/");
            if (slash == std::wstring::npos) return;
            const std::wstring parent = fs::NormalizePath(path.substr(0, slash + 1));
            if (_wcsicmp(parent.c_str(), tab->current_path.c_str()) != 0) return;
            const std::wstring_view name(path.data() + slash + 1, path.size() - slash - 1);
            for (const auto& entry : *tab->snapshot) {
                if (entry.name.size() == name.size() &&
                    _wcsnicmp(entry.name.data(), name.data(), name.size()) == 0) {
                    found = entry.attrs ? entry.attrs
                        : (entry.is_dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL);
                    hit = true;
                    return;
                }
            }
        });
    });
    if (!hit) found = GetFileAttributesW(path.c_str());
    g_drag_attr_cache.emplace(key, found);
    return found;
}

void ClearDropFeedback(AppState& s) {
    g_drag_attr_cache.clear();
    g_drag_temp_dirs_cached = false;
    g_drag_temp_dir.clear();
    g_drag_raw_temp_dir.clear();
    g_drag_stage_root.clear();
    if (s.renderer.SidebarUndocked() && !s.renderer.SidebarPeekPinned()) CloseSidebarPeek(s);
    HoverPaneLayoutControls(s, ui::HitTestResult{});
    ui::SetDragVisualFeedback({});
    s.dropLaunchProgram.clear();
    s.dropLaunchShortcut.clear();
    s.toolbarDropMode = false;
    s.toolbarDropSources.clear();
    s.toolbarDropProgram.clear();
    s.dropToolbarApp = -1;
    s.dropToolbarForce = false;
    s.dropToolbarPin = false;
    s.dropRow = -1;
    s.dropPaneIndex = -1;
    s.dropHeader = false;
    s.dropParent = false;
    s.dropBreadcrumb = -1;
    s.dropSidebar = -1;
    s.dropTray = false;
    s.dragFilesOver = false;
    s.dropTrayMove = false;
    s.dropTrayShelf = 0;
    s.dropQuickAccess = false;
    AiAssistantDragLeave(s);
    s.dropFavorite = -1;
    s.dropFavoriteAdd = false;
    SetFavoritesBarDropGroup({});
    s.dropBadge.clear();
    s.dropBadgeMove = false;
    s.dropDestDir.clear();
    s.springRow = -1;
    s.springStart = 0;
    s.springTab = -1;
    s.springTabStart = 0;
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

std::wstring BaseName(const std::wstring& path) {
    std::wstring_view v = path;
    if (v.size() > 1 && v.back() == L'\\') v.remove_suffix(1);
    auto pos = v.find_last_of(L"\\/");
    return std::wstring(pos != std::wstring::npos ? v.substr(pos + 1) : v);
}

bool PointOnPaneHeader(const AppState& s, const ui::WindowViewModel& vm,
                              int pane_index, float x, float y) {
    D2D1_RECT_F rc{};
    if (pane_index >= 0 && pane_index < static_cast<int>(vm.pane_slots.size())) {
        rc = vm.pane_slots[static_cast<size_t>(pane_index)].rect;
    } else if (vm.pane_slots.empty() && pane_index == 0) {
        rc = s.renderer.ContentRect(static_cast<float>(s.compositor.Width()),
                                    static_cast<float>(s.compositor.Height()));
    } else {
        return false;
    }
    const float header = s.renderer.PaneHeaderHeight();
    return x >= rc.left && x < rc.right && y >= rc.top && y < rc.top + header;
}

// Folder path, or a .lnk that DropExecute will resolve. No COM on drag-over.
std::wstring HeaderDropHint(AppState& s, const std::vector<std::wstring>& sources) {
    for (const auto& source : sources) {
        const DWORD attrs = DragSourceAttrs(s, source);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
            return source;
    }
    for (const auto& source : sources) {
        if (ui::LooksLikeFolderShortcut(source)) return source;
    }
    return {};
}

std::wstring ResolveHeaderDropFolder(const std::vector<std::wstring>& sources) {
    std::wstring folder = ui::FirstDroppableFolder(sources);
    if (!folder.empty()) return fs::NormalizePath(folder);
    for (const auto& source : sources) {
        if (!ui::LooksLikeFolderShortcut(source)) continue;
        fs::DirEntry entry;
        if (app::ResolveLink(source, entry) && entry.link_target_is_dir &&
            !entry.link_target.empty())
            return fs::NormalizePath(entry.link_target);
    }
    return {};
}

// The program a file row hands dropped items to: an .exe/.com/.bat/.cmd, or a
// shortcut to one, as in Explorer. Shortcut targets were resolved by the
// listing worker, so DragOver reads only the snapshot.
static std::wstring DropLaunchProgramAt(const app::Tab& tab, int index) {
    const auto& entry = tab.EntryAt(index);
    if (entry.is_dir || entry.change_record_only || !entry.recycle_path.empty()) return {};
    if (ui::LooksLikeFolderShortcut(entry.name)) {
        return !entry.link_target.empty() && !entry.link_target_is_dir &&
                ui::IsDropLaunchProgram(entry.link_target)
            ? entry.link_target : std::wstring();
    }
    std::wstring full = EntryFullPath(tab, index);
    return ui::IsDropLaunchProgram(full) ? full : std::wstring();
}

// Resolves the drop target under pt (client coords), updates feedback state,
// and returns the DROPEFFECT_* to report back. Also drives the 800ms
// spring-loaded folder enter and Esc-back.
static DWORD FolderDropEffect(DWORD key_state, const std::vector<std::wstring>& sources,
                              const std::wstring& dest, DWORD allowed, DWORD preferred_effect);

// The phone folder Pulse's own drag-out started in (StartDragOut): its rows
// released over that same folder are not a target, as in Explorer.
static std::wstring g_drag_device_dir;

// A phone folder that takes a drop: the shell copies into it (MTP), run in
// the host by DropExecute. False for a phone's root, a read-only storage, an
// iPhone and folders whose shell item is not known yet.
static bool DeviceDropFolder(const std::wstring& dest) {
    if (!fs::IsDevicePath(dest)) return false;
    const auto& devices = app::DeviceRegistry::Instance();
    return devices.FolderWritable(dest) && !devices.FolderShellId(dest).empty();
}

// Drag of a phone's items (shell item ids, no CF_HDROP): only the shell can
// read them, so they land in a folder and nowhere else.
static bool ShellItemDrag(const std::vector<std::wstring>& sources) {
    return !sources.empty() && ui::IsShellItemId(sources.front());
}

// Drops the target ResolveDropTargetImpl picked; the toolbar keeps its mode.
static DWORD RejectDropTarget(AppState& s) {
    s.dropRow = -1;
    s.dropPaneIndex = -1;
    s.dropHeader = false;
    s.dropParent = false;
    s.dropBreadcrumb = -1;
    s.dropSidebar = -1;
    s.dropTray = false;
    s.dropQuickAccess = false;
    s.dropFavorite = -1;
    s.dropFavoriteAdd = false;
    SetFavoritesBarDropGroup({});
    s.dropToolbarApp = -1;
    s.dropToolbarPin = false;
    s.dropDestDir.clear();
    s.dropLaunchProgram.clear();
    s.dropLaunchShortcut.clear();
    s.dropBadge = l10n::Get(l10n::StringId::DragHintNoTarget);
    s.dropBadgeMove = false;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return DROPEFFECT_NONE;
}

enum class DropSourceKind {
    Files,
    VirtualFiles,
    BandizipFast,
};

static void EnsureDragTempDirs() {
    if (g_drag_temp_dirs_cached) return;
    g_drag_temp_dir = app::TempDirectory();
    g_drag_raw_temp_dir = common::RawTempDirectory();
    g_drag_stage_root = app::DropStageRoot();
    g_drag_temp_dirs_cached = true;
}

static bool IsExternalTemporaryDrop(const AppState& s, const std::vector<std::wstring>& sources) {
    if (g_internal_drag || s.trayDragOut || FloatingShelfDragActive(s) ||
        sources.empty() || ShellItemDrag(sources)) {
        return false;
    }
    EnsureDragTempDirs();
    if (common::AreAllExternalTempPaths(sources, g_drag_temp_dir, g_drag_raw_temp_dir, g_drag_stage_root)) {
        return true;
    }
    return std::all_of(sources.begin(), sources.end(), [](const std::wstring& p) {
        return common::IsBarePlaceholderFilename(p);
    });
}

static bool HasNonPinnableTempOrPlaceholder(const AppState& s, const std::vector<std::wstring>& sources) {
    if (g_internal_drag || s.trayDragOut || FloatingShelfDragActive(s) ||
        sources.empty() || ShellItemDrag(sources)) {
        return false;
    }
    EnsureDragTempDirs();
    return std::any_of(sources.begin(), sources.end(), [&](const std::wstring& p) {
        return common::IsBarePlaceholderFilename(p) ||
               common::Is7ZipPrePlaceholderDir(p, g_drag_temp_dir, g_drag_raw_temp_dir) ||
               common::IsExternalTempPath(p, g_drag_temp_dir, g_drag_raw_temp_dir, g_drag_stage_root);
    });
}

static bool StageExternalSourcesOrReport(AppState& s,
                                         const std::vector<std::wstring>& sources,
                                         bool external_drag,
                                         const std::wstring& temp_dir,
                                         const std::wstring& stage_root,
                                         bool same_volume_only_for_custom,
                                         DWORD effect,
                                         std::vector<std::wstring>& staged) {
    staged = sources;
    if (!external_drag || temp_dir.empty() || sources.empty()) return true;
    const std::wstring stage_temp_dir =
        common::EffectiveTempRootForStage(sources, temp_dir, stage_root, same_volume_only_for_custom);
    const auto result = app::StageDropSources(sources, stage_temp_dir, stage_root, staged);
    if (result.error) {
        wchar_t error[128]{};
        swprintf_s(error, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), result.error);
        s.notification_toast.Show(s.hwnd,
            l10n::Get(effect == DROPEFFECT_MOVE ? l10n::StringId::OpMoveFailed : l10n::StringId::OpCopyFailed),
            result.source + L"\n" + error, false);
        s.notification_toast.SetKind(ui::fluent::InfoBarKind::Error);
        return false;
    }
    return true;
}

static bool IsReadonlyNetworkTabPath(AppState& s, const std::wstring& dest) {
    if (dest.empty()) return false;
    const std::wstring norm = fs::NormalizePath(dest);
    bool readonly = false;
    ForEachPane(s, [&](app::Pane& pane) {
        if (readonly) return;
        const app::Tab* pane_tab = pane.ActiveTab();
        if (pane_tab && pane_tab->net_readonly &&
            path::EqualInsensitive(fs::NormalizePath(pane_tab->current_path), norm)) {
            readonly = true;
        }
    });
    return readonly;
}

static DWORD ResolveDropTargetImpl(AppState& s, const std::vector<std::wstring>& sources,
                                   POINT pt, DWORD key_state, DWORD allowed,
                                   DWORD preferred_effect, DropSourceKind source_kind);

DWORD ResolveDropTarget(AppState& s, const std::vector<std::wstring>& sources,
                        POINT pt, DWORD key_state, DWORD allowed,
                        DWORD preferred_effect) {
    struct FeedbackOnReturn {
        const AppState& state;
        ~FeedbackOnReturn() { ui::SetDragVisualFeedback(state.dropBadge); }
    } feedback{s};
    const DWORD effect = ResolveDropTargetImpl(s, sources, pt, key_state, allowed, preferred_effect,
                                               DropSourceKind::Files);
    if (effect == DROPEFFECT_NONE) return effect;
    if (!g_drag_device_dir.empty() && _wcsicmp(g_drag_device_dir.c_str(), s.dropDestDir.c_str()) == 0)
        return RejectDropTarget(s);
    if (!ShellItemDrag(sources)) return effect;
    // A phone's items: copied or moved into a folder by the shell, never
    // staged, starred, pinned, tagged, opened with an app or as a pane title.
    const bool folder = !s.dropDestDir.empty() && !s.dropTray && !s.dropQuickAccess &&
        !s.dropFavoriteAdd && FavoritesBarDropGroup().empty() && !s.dropHeader &&
        s.dropLaunchProgram.empty() && s.dropToolbarApp < 0 && !s.dropToolbarPin &&
        (!fs::IsVirtualPath(s.dropDestDir) || DeviceDropFolder(s.dropDestDir) || IsVfsFolder(s.dropDestDir));
    if (!folder || (effect != DROPEFFECT_COPY && effect != DROPEFFECT_MOVE)) return RejectDropTarget(s);
    return effect;
}

DWORD ResolveVirtualFileDrop(AppState& s, const std::vector<std::wstring>& names, POINT pt, DWORD keys, DWORD allowed) {
    struct FeedbackOnReturn {
        const AppState& state;
        ~FeedbackOnReturn() { ui::SetDragVisualFeedback(state.dropBadge); }
    } feedback{s};
    if (names.empty() || !(allowed & DROPEFFECT_COPY)) return RejectDropTarget(s);
    const DWORD effect = ResolveDropTargetImpl(s, names, pt, keys, DROPEFFECT_COPY, DROPEFFECT_COPY,
                                               DropSourceKind::VirtualFiles);
    if (effect == DROPEFFECT_NONE) return DROPEFFECT_NONE;
    // A virtual file has no filesystem source path to pin, stage, open, tag,
    // or move. Only a physical writable folder picked by the normal hit test can take it.
    if (effect != DROPEFFECT_COPY || s.dropDestDir.empty() || fs::IsVirtualPath(s.dropDestDir) ||
        IsVfsFolder(s.dropDestDir) || DeviceDropFolder(s.dropDestDir) ||
        app::IsUncServerRoot(s.dropDestDir) || IsReadonlyNetworkTabPath(s, s.dropDestDir) ||
        s.dropTray || s.dropQuickAccess || s.dropFavoriteAdd || !FavoritesBarDropGroup().empty() ||
        s.dropHeader || !s.dropLaunchProgram.empty() || s.dropToolbarApp >= 0 || s.dropToolbarPin) {
        return RejectDropTarget(s);
    }
    return DROPEFFECT_COPY;
}

void CompleteVirtualFileDrop(AppState& s, bool ok, const std::wstring& destination,
                             const std::vector<std::wstring>& top_level) {
    if (!ok) {
        if (s.hwnd) {
            s.notification_toast.Show(s.hwnd, l10n::Get(l10n::StringId::OpCopyFailed), destination, false);
            s.notification_toast.SetKind(ui::fluent::InfoBarKind::Error);
        }
        return;
    }
    const std::wstring norm_dest = fs::NormalizePath(destination);
    if (norm_dest.empty()) return;
    s.store.MarkDirty(norm_dest);

    app::Pane* target_pane = nullptr;
    app::Tab* target_tab = nullptr;
    if (s.pane) {
        if (auto* active_tab = s.pane->ActiveTab();
            active_tab && _wcsicmp(fs::NormalizePath(active_tab->current_path).c_str(), norm_dest.c_str()) == 0) {
            target_pane = s.pane;
            target_tab = active_tab;
        }
    }
    if (!target_pane) {
        ForEachPane(s, [&](app::Pane& pane) {
            if (target_pane) return;
            if (auto* tab = pane.ActiveTab();
                tab && _wcsicmp(fs::NormalizePath(tab->current_path).c_str(), norm_dest.c_str()) == 0) {
                target_pane = &pane;
                target_tab = tab;
            }
        });
    }
    if (target_pane && target_tab) {
        ArmArrivalSelection(s, target_pane, 0, 10000);
        s.arrivalSelect.expected_only = !top_level.empty();
        s.arrivalSelect.until = 0;
        for (const auto& path : top_level) ExpectArrival(s, path);
        ApplyArrivalSelection(s, *target_pane, *target_tab, target_pane == s.pane);
    }

    const auto* active = ActiveTab(s);
    if (active && _wcsicmp(fs::NormalizePath(active->current_path).c_str(), norm_dest.c_str()) == 0) {
        RefreshActiveTab(s, RefreshReason::OperationCompleted);
    } else {
        RefreshPath(s, norm_dest, RefreshReason::OperationCompleted);
    }
}

DWORD ExecuteVirtualFileDrop(AppState& s, const std::vector<std::wstring>& names,
                             std::vector<VirtualDropItem> items, IDataObject* data,
                             POINT pt, DWORD keys, DWORD allowed) {
    SettleDropScroll(s, pt);
    if (!data || items.empty() || ResolveVirtualFileDrop(s, names, pt, keys, allowed) != DROPEFFECT_COPY) {
        ClearDropFeedback(s);
        s.springEntered = false;
        return DROPEFFECT_NONE;
    }
    const std::wstring destination = s.dropDestDir;
    const HWND notify_hwnd = s.hwnd;
    ClearDropFeedback(s);
    s.springEntered = false;
    if (destination.empty()) return DROPEFFECT_NONE;

    auto on_complete = [notify_hwnd, destination](bool ok, std::vector<std::wstring> top_level) {
        if (!notify_hwnd) return;
        auto* payload = new (std::nothrow) VirtualDropDonePayload{ok, destination, std::move(top_level)};
        if (!payload) return;
        if (!PostMessageW(notify_hwnd, kVirtualDropDoneMessage, 0, reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    };
    return ops::QueueVirtualFileDrop(destination, data, std::move(items), std::move(on_complete))
        ? DROPEFFECT_COPY : DROPEFFECT_NONE;
}

DWORD ResolveBandizipFastDrop(AppState& s, POINT pt, DWORD keys, DWORD allowed) {
    struct FeedbackOnReturn {
        const AppState& state;
        ~FeedbackOnReturn() { ui::SetDragVisualFeedback(state.dropBadge); }
    } feedback{s};
    if (!(allowed & DROPEFFECT_COPY)) return RejectDropTarget(s);
    static const std::vector<std::wstring> kNoSources;
    const DWORD effect = ResolveDropTargetImpl(s, kNoSources, pt, keys, DROPEFFECT_COPY, DROPEFFECT_COPY,
                                               DropSourceKind::BandizipFast);
    if (effect == DROPEFFECT_NONE) return DROPEFFECT_NONE;
    if (effect != DROPEFFECT_COPY || s.dropDestDir.empty() ||
        s.dropTray || s.dropQuickAccess || s.dropFavoriteAdd || !FavoritesBarDropGroup().empty() ||
        s.dropHeader || !s.dropLaunchProgram.empty() || s.dropToolbarApp >= 0 || s.dropToolbarPin) {
        return RejectDropTarget(s);
    }
    return DROPEFFECT_COPY;
}

std::wstring ExecuteBandizipFastDrop(AppState& s, POINT pt, DWORD keys, DWORD allowed) {
    SettleDropScroll(s, pt);
    const DWORD effect = ResolveBandizipFastDrop(s, pt, keys, allowed);
    const std::wstring dest = s.dropDestDir;
    ClearDropFeedback(s);
    s.springEntered = false;
    if (effect != DROPEFFECT_COPY || dest.empty()) return {};
    const std::wstring normalized = ui::NormalizeBandizipDropPath(dest);
    if (normalized.empty()) return {};
    const DWORD attrs = GetFileAttributesW(normalized.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return {};
    return normalized;
}

std::wstring ResolveDirectDropFolder(AppState& s, POINT pt, DWORD keys, DWORD allowed) {
    if (!(allowed & DROPEFFECT_COPY)) return {};
    // Alt / Ctrl+Shift creates shortcuts via CF_HDROP, never direct archive extraction.
    if ((keys & MK_ALT) != 0 || ((keys & MK_CONTROL) != 0 && (keys & MK_SHIFT) != 0)) return {};
    if (s.aiAssistant.open &&
        s.renderer.AiPanel().Contains(static_cast<float>(pt.x), static_cast<float>(pt.y))) {
        return {};
    }

    ui::WindowViewModel vm = BuildVm(s);
    const D2D1_RECT_F rect = D2D1::RectF(0, 0, static_cast<float>(s.compositor.Width()),
                                         static_cast<float>(s.compositor.Height()));
    ui::HitTestResult hit = s.renderer.HitTest(vm, rect, static_cast<float>(pt.x), static_cast<float>(pt.y));
    if ((hit.region == ui::HitTestResult::SidebarWorkspaceAction ||
         hit.region == ui::HitTestResult::SidebarItemExpand) &&
        WorkspaceIndexFromPath(hit.path) >= 0) {
        hit.region = ui::HitTestResult::SidebarItem;
    }
    if (hit.region == ui::HitTestResult::ToolbarPinLabel || hit.region == ui::HitTestResult::ToolbarPin) {
        return {};
    }

    const bool on_strip_tab = hit.region == ui::HitTestResult::Tab && hit.index >= 0 &&
                              hit.index < static_cast<int>(s.window_tabs.items.size());
    app::Pane* hitPane = PaneAtSlot(s, hit.pane_index);
    app::Tab* tab = hitPane ? hitPane->ActiveTab() : ActiveTab(s);
    if (!tab) return {};

    const auto& drop_pane = hit.pane_index >= 0 && hit.pane_index < static_cast<int>(vm.pane_slots.size())
        ? vm.pane_slots[static_cast<size_t>(hit.pane_index)].pane : vm.pane;
    const bool tree_row_hit = drop_pane.tree && (hit.region == ui::HitTestResult::Row ||
        hit.region == ui::HitTestResult::RowCheck || hit.region == ui::HitTestResult::TreeSticky);
    if (tree_row_hit) {
        const int view = hit.region == ui::HitTestResult::TreeSticky ? hit.index : drop_pane.ViewIndex(hit.index);
        const int folder = ui::DetailsTreeDropFolderRow(*drop_pane.tree, view);
        if (folder >= 0) {
            hit.region = ui::HitTestResult::Row;
            hit.index = drop_pane.SourceIndex(folder);
        } else if (hit.region == ui::HitTestResult::TreeSticky) {
            return {};
        }
    }

    const std::wstring layout_drop_path = PaneLayoutDropPath(s, hit);
    const bool layout_drop = hit.region == ui::HitTestResult::PaneLayoutCell ||
                             hit.region == ui::HitTestResult::PaneLayoutPeek;
    const bool file_row = hit.region == ui::HitTestResult::Row && hit.index >= 0 &&
        tab->snapshot && hit.index < static_cast<int>(tab->EntryCount()) && !tab->EntryAt(hit.index).is_dir;
    if (file_row && hit.on_name && !DropLaunchProgramAt(*tab, hit.index).empty()) {
        // Dropping on an executable/shortcut row launches it via CF_HDROP.
        return {};
    }

    std::wstring dest;
    if (layout_drop) {
        dest = layout_drop_path;
    } else if (hit.region == ui::HitTestResult::ColumnStripRow ||
               hit.region == ui::HitTestResult::ColumnStripBlank) {
        const auto& strip = drop_pane.column_strip;
        const ui::ColumnStripColumnView* column = nullptr;
        if (hit.sub_index == ui::kColumnStripChildId && strip.has_child)
            column = &strip.child;
        else if (hit.sub_index >= 0 && static_cast<size_t>(hit.sub_index) < strip.ancestors.size())
            column = &strip.ancestors[static_cast<size_t>(hit.sub_index)];
        if (!strip.Active() || tab->net_readonly || !column || column->error || column->path.empty()) return {};
        dest = column->path;
        if (hit.region == ui::HitTestResult::ColumnStripRow) {
            if (!column->snapshot || !column->rows || hit.index < 0 ||
                static_cast<size_t>(hit.index) >= column->rows->size()) return {};
            const int source = (*column->rows)[static_cast<size_t>(hit.index)];
            if (source < 0 || static_cast<size_t>(source) >= column->snapshot->size()) return {};
            const auto& entry = (*column->snapshot)[static_cast<size_t>(source)];
            if (entry.change_record_only || !entry.recycle_path.empty()) return {};
            if (entry.is_dir) {
                if (!entry.full_path.empty()) {
                    dest = entry.full_path;
                } else {
                    if (dest.back() != L'\\' && dest.back() != L'/') dest += L'\\';
                    dest += entry.name;
                }
            }
        }
    } else if (hit.region == ui::HitTestResult::Row && hit.index >= 0 &&
               tab->snapshot && hit.index < static_cast<int>(tab->EntryCount()) &&
               tab->EntryAt(hit.index).is_dir) {
        if (tab->net_readonly || tab->EntryAt(hit.index).change_record_only ||
            !tab->EntryAt(hit.index).recycle_path.empty()) {
            return {};
        }
        dest = EntryFullPath(*tab, hit.index);
    } else if (on_strip_tab) {
        const app::Tab* view = s.window_tabs.items[static_cast<size_t>(hit.index)]->ActiveFolder();
        if (!view || view->net_readonly || view->current_path.empty()) return {};
        dest = view->current_path;
    } else if (((hit.region == ui::HitTestResult::FavoritesBarItem ||
                 hit.region == ui::HitTestResult::FavoritesBarChevron) && hit.index < 0) ||
               ((hit.region == ui::HitTestResult::SidebarItem ||
                 hit.region == ui::HitTestResult::SidebarItemExpand) && hit.path == app::MakeStarredPath())) {
        return {};
    } else if (hit.region == ui::HitTestResult::FavoritesBarItem ||
               hit.region == ui::HitTestResult::FavoritesBarChevron) {
        if (!FavoritesBarGroupAt(s, hit).empty()) return {};
        dest = FavoritesBarDropFolder(s, hit, nullptr);
    } else if (hit.region == ui::HitTestResult::DropParent || hit.region == ui::HitTestResult::NavUp) {
        if (tab->current_path.empty() || fs::IsVirtualPath(tab->current_path)) return {};
        const std::wstring parent = fs::ParentPath(tab->current_path);
        if (parent.empty() || parent == tab->current_path) return {};
        dest = parent;
    } else if (hit.region == ui::HitTestResult::BreadcrumbSegment && !hit.path.empty()) {
        dest = hit.path;
    } else if ((hit.region == ui::HitTestResult::SidebarHeader ||
                hit.region == ui::HitTestResult::SidebarHeaderAction) &&
               hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
               vm.sidebar[static_cast<size_t>(hit.index)].add_action ==
                   ui::SidebarAddAction::AddQuickAccess) {
        return {};
    } else if (hit.region == ui::HitTestResult::SidebarItem && !hit.path.empty()) {
        if (hit.path.starts_with(L"pulse:workspace:")) {
            std::wstring kind, rest;
            app::ParsePulsePath(hit.path, &kind, &rest);
            const int wi = _wtoi(rest.c_str());
            if (wi >= 0 && wi < static_cast<int>(s.places.workspaces.size())) {
                dest = s.places.workspaces[static_cast<size_t>(wi)].root;
            }
        } else if (!hit.path.starts_with(L"pulse:")) {
            dest = hit.path;
        }
    } else if (hit.pane_index >= 0 &&
               PointOnPaneHeader(s, vm, hit.pane_index,
                                 static_cast<float>(pt.x), static_cast<float>(pt.y))) {
        if (tab->net_readonly) return {};
        dest = tab->current_path;
    } else if (hit.pane_index >= 0 ||
               hit.region == ui::HitTestResult::Row ||
               hit.region == ui::HitTestResult::Pane ||
               hit.region == ui::HitTestResult::PaneHeader ||
               hit.region == ui::HitTestResult::ColumnHeader ||
               hit.region == ui::HitTestResult::FilterBox ||
               (hit.region == ui::HitTestResult::Scrollbar && hit.sub_index != 3)) {
        if (tab->net_readonly) return {};
        dest = tab->current_path;
    }

    if (dest.empty() || fs::IsVirtualPath(dest) || IsVfsFolder(dest) ||
        DeviceDropFolder(dest) || app::IsUncServerRoot(dest) ||
        IsReadonlyNetworkTabPath(s, dest) ||
        (tab->net_readonly && path::EqualInsensitive(fs::NormalizePath(tab->current_path),
                                                     fs::NormalizePath(dest)))) {
        return {};
    }
    return ui::NormalizeSevenZipTargetDir(dest);
}

static DWORD ResolveDropTargetImpl(AppState& s, const std::vector<std::wstring>& sources,
                                   POINT pt, DWORD key_state, DWORD allowed,
                                   DWORD preferred_effect, DropSourceKind source_kind) {
    s.dropRow = -1;
    s.dropPaneIndex = -1;
    s.dropHeader = false;
    s.dropParent = false;
    s.dropBreadcrumb = -1;
    s.dropSidebar = -1;
    s.dropTray = false;
    s.dropQuickAccess = false;
    s.dropFavorite = -1;
    s.dropFavoriteAdd = false;
    SetFavoritesBarDropGroup({});
    s.dropDestDir.clear();
    s.dropLaunchProgram.clear();
    s.dropLaunchShortcut.clear();
    s.dropBadge = l10n::Get(l10n::StringId::DragHintReleaseCancel);
    s.dropBadgeMove = false;
    s.dropBadgeX = float(pt.x);
    s.dropBadgeY = float(pt.y);
    // Files from outside (or another pane) are over the window: the shelf
    // opens its 复制暂存 / 移动暂存 halves. Shift picks the move half anywhere.
    const bool shift = (key_state & MK_SHIFT) != 0;
    const bool file_sources = source_kind == DropSourceKind::Files;
    const bool bandizip_fast = source_kind == DropSourceKind::BandizipFast;
    if (file_sources && !s.trayDragOut && !sources.empty() && !ShellItemDrag(sources)) {
        if (!s.dragFilesOver) InvalidateRect(s.hwnd, nullptr, FALSE);
        s.dragFilesOver = true;
        s.dropTrayMove = shift && (allowed & DROPEFFECT_MOVE) != 0;
    }
    if (bandizip_fast && !(allowed & DROPEFFECT_COPY))
        return RejectDropTarget(s);
    if ((!bandizip_fast && sources.empty()) || !(allowed & (DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK)))
        return DROPEFFECT_NONE;

    if (file_sources && !ShellItemDrag(sources) && AiAssistantDragOver(s, sources, pt)) {
        s.dropBadge = l10n::Get(l10n::StringId::AiAsstAttachDropBadge);
        s.dropBadgeMove = false;
        return DROPEFFECT_COPY;
    }
    AiAssistantDragLeave(s);
    if (!file_sources && s.aiAssistant.open &&
        s.renderer.AiPanel().Contains(static_cast<float>(pt.x), static_cast<float>(pt.y))) {
        return RejectDropTarget(s);
    }
    DragSidebarPeek(s, pt);

    // The toolbar holds the pinned apps while files are dragged over the
    // window; the layout (and so the hit test) depends on it.
    if (file_sources) UpdateToolbarDropMode(s, sources);
    ui::WindowViewModel vm = BuildVm(s);
    D2D1_RECT_F rect = D2D1::RectF(0, 0, (float)s.compositor.Width(), (float)s.compositor.Height());
    ui::HitTestResult hit = s.renderer.HitTest(vm, rect, (float)pt.x, (float)pt.y);
    HoverPaneLayoutControls(s, hit, true);
    const std::wstring layout_drop_path = PaneLayoutDropPath(s, hit);
    const bool layout_drop = hit.region == ui::HitTestResult::PaneLayoutCell || hit.region == ui::HitTestResult::PaneLayoutPeek;
    // Near either end of a long path in the 地址栏: page it that way.
    if ((hit.region == ui::HitTestResult::AddressBar || hit.region == ui::HitTestResult::BreadcrumbSegment) &&
        s.renderer.DragScrollBreadcrumb(vm, rect.right, (float)pt.x)) {
        InvalidateRect(s.hwnd, nullptr, FALSE);
        hit = s.renderer.HitTest(vm, rect, (float)pt.x, (float)pt.y);
    }
    if ((hit.region == ui::HitTestResult::SidebarWorkspaceAction || hit.region == ui::HitTestResult::SidebarItemExpand) &&
        WorkspaceIndexFromPath(hit.path) >= 0) hit.region = ui::HitTestResult::SidebarItem;
    DWORD toolbar_effect = DROPEFFECT_NONE;
    if (file_sources && ResolveToolbarAppDrop(s, vm, hit, sources, pt, key_state, allowed, toolbar_effect)) {
        s.springRow = -1;
        return toolbar_effect;
    }

    // Resting on a tab of the strip opens it (M6e); the tab takes the drop
    // into the folder it shows.
    const bool on_strip_tab = hit.region == ui::HitTestResult::Tab && hit.index >= 0 &&
                              hit.index < static_cast<int>(s.window_tabs.items.size());
    if (app::AdvanceTabSpring(s.springTab, s.springTabStart, on_strip_tab ? hit.index : -1, s.window_tabs.active,
                              GetTickCount64()))
        SwitchTab(s, static_cast<size_t>(hit.index));

    app::Pane* hitPane = PaneAtSlot(s, hit.pane_index);
    app::Tab* tab = hitPane ? hitPane->ActiveTab() : ActiveTab(s);
    if (!tab) return bandizip_fast ? RejectDropTarget(s) : DROPEFFECT_NONE;

    const auto& drop_pane = hit.pane_index >= 0 && hit.pane_index < static_cast<int>(vm.pane_slots.size())
        ? vm.pane_slots[static_cast<size_t>(hit.pane_index)].pane : vm.pane;
    const bool tree_row_hit = drop_pane.tree && (hit.region == ui::HitTestResult::Row ||
        hit.region == ui::HitTestResult::RowCheck || hit.region == ui::HitTestResult::TreeSticky);
    if (tree_row_hit) {
        const int view = hit.region == ui::HitTestResult::TreeSticky ? hit.index : drop_pane.ViewIndex(hit.index);
        const int folder = ui::DetailsTreeDropFolderRow(*drop_pane.tree, view);
        if (folder >= 0) {
            hit.region = ui::HitTestResult::Row;
            hit.index = drop_pane.SourceIndex(folder);
        } else if (hit.region == ui::HitTestResult::TreeSticky) return RejectDropTarget(s);
    }

    std::wstring destName;
    const bool on_row = hit.region == ui::HitTestResult::Row && hit.index >= 0 &&
        tab->snapshot && hit.index < static_cast<int>(tab->EntryCount());
    const fs::DirEntry hit_entry = on_row ? tab->EntryAt(static_cast<size_t>(hit.index)) : fs::DirEntry{};
    std::wstring launcher_folder;
    if (hit_entry.pc_launcher) launcher_folder = app::ThisPcLauncherFolder(hit_entry.full_path);
    const bool file_row = on_row && !hit_entry.is_dir && !hit_entry.pc_launcher;
    // A program opens the items only when they land on its icon or name;
    // the rest of its row takes them into the folder, like blank space.
    const std::wstring launch_program = file_sources && file_row && hit.on_name
        ? DropLaunchProgramAt(*tab, hit.index) : std::wstring();
    if (layout_drop) {
        if (layout_drop_path.empty() || fs::IsVirtualPath(layout_drop_path)) return RejectDropTarget(s);
        s.springRow = -1;
        s.dropDestDir = layout_drop_path;
        s.dropPaneIndex = -1;
        destName = BaseName(layout_drop_path);
    } else if (hit.region == ui::HitTestResult::ColumnStripRow ||
               hit.region == ui::HitTestResult::ColumnStripBlank) {
        // A Miller column has its own listing. Its row numbers are unrelated
        // to the active folder, and its background denotes its own directory.
        const auto& strip = drop_pane.column_strip;
        const ui::ColumnStripColumnView* column = nullptr;
        if (hit.sub_index == ui::kColumnStripChildId && strip.has_child)
            column = &strip.child;
        else if (hit.sub_index >= 0 && static_cast<size_t>(hit.sub_index) < strip.ancestors.size())
            column = &strip.ancestors[static_cast<size_t>(hit.sub_index)];
        if (!strip.Active() || tab->net_readonly || !column || column->error || column->path.empty())
            return RejectDropTarget(s);
        s.dropDestDir = column->path;
        if (hit.region == ui::HitTestResult::ColumnStripRow) {
            if (!column->snapshot || !column->rows || hit.index < 0 ||
                static_cast<size_t>(hit.index) >= column->rows->size()) return RejectDropTarget(s);
            const int source = (*column->rows)[static_cast<size_t>(hit.index)];
            if (source < 0 || static_cast<size_t>(source) >= column->snapshot->size())
                return RejectDropTarget(s);
            const auto& entry = (*column->snapshot)[static_cast<size_t>(source)];
            if (entry.change_record_only || !entry.recycle_path.empty()) return RejectDropTarget(s);
            if (entry.is_dir) {
                if (!entry.full_path.empty()) {
                    s.dropDestDir = entry.full_path;
                } else {
                    if (s.dropDestDir.back() != L'\\' && s.dropDestDir.back() != L'/') s.dropDestDir += L'\\';
                    s.dropDestDir += entry.name;
                }
            }
        }
        if (fs::IsVirtualPath(s.dropDestDir) && !IsVfsFolder(s.dropDestDir)) return RejectDropTarget(s);
        s.springRow = -1;
        destName = BaseName(s.dropDestDir);
        if (destName.empty()) destName = s.dropDestDir;
    } else if (on_row && (hit_entry.is_dir || !launcher_folder.empty())) {
        if (!file_sources && tab->net_readonly) return RejectDropTarget(s);
        if (hit_entry.change_record_only || !hit_entry.recycle_path.empty())
            return bandizip_fast ? RejectDropTarget(s) : DROPEFFECT_NONE;
        std::wstring full = launcher_folder.empty() ? EntryFullPath(*tab, hit.index) : std::move(launcher_folder);
        if (full.empty()) return bandizip_fast ? RejectDropTarget(s) : DROPEFFECT_NONE;
        // The dragged folder's own row neither accepts the drop nor
        // spring-opens: pausing on it right after the drag starts is common.
        if (!bandizip_fast && ui::DropIntoOwnFolder(sources, full)) {
            s.springRow = -1;
            s.dropBadge = l10n::Get(l10n::StringId::DragDropIntoSelf);
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_NONE;
        }
        s.dropDestDir = full;
        s.dropRow = hit.index;
        s.dropPaneIndex = hit.pane_index;
        destName = hit_entry.name;

        // Spring-loaded: hover 800ms on a folder row enters it (ui.md §7.8).
        if (s.springRow != hit.index) {
            s.springRow = hit.index;
            s.springStart = GetTickCount64();
        } else if (GetTickCount64() - s.springStart >= 800) {
            if (tree_row_hit && ExpandDetailsTreeDropFolder(s, *tab, full)) {
                s.springStart = GetTickCount64();
            } else {
                s.springEntered = true;
                s.springRow = -1;
                if (hitPane && hitPane != s.pane) FocusPane(s, hitPane);
                NavigateTo(s, full);
                return DROPEFFECT_NONE;
            }
        }
    } else if (!launch_program.empty()) {
        // Items dropped on a program open with it ("用 X 打开"); nothing is
        // copied or moved, so the source never deletes on a COPY result.
        s.springRow = -1;
        const DWORD effect = (allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY
            : (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : DROPEFFECT_NONE;
        // A program is not handed itself (its row or its shortcut's target).
        if (effect == DROPEFFECT_NONE || ui::DropIntoOwnFolder(sources, launch_program) ||
            ui::DropIntoOwnFolder(sources, EntryFullPath(*tab, hit.index))) {
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_NONE;
        }
        s.dropLaunchProgram = launch_program;
        s.dropLaunchShortcut = ui::LooksLikeFolderShortcut(tab->EntryAt(hit.index).name)
            ? EntryFullPath(*tab, hit.index) : std::wstring();
        s.dropRow = hit.index;
        s.dropPaneIndex = hit.pane_index;
        s.dropBadge = std::wstring(l10n::Get(l10n::StringId::OpenWith).c_str()) +
            fs::StripLnkSuffix(tab->EntryAt(hit.index).name) + l10n::Get(l10n::StringId::Text2758).c_str();
        s.dropBadgeX = (float)pt.x;
        s.dropBadgeY = (float)pt.y;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return effect;
    } else if (on_strip_tab) {
        s.springRow = -1;
        const app::Tab* view = s.window_tabs.items[static_cast<size_t>(hit.index)]->ActiveFolder();
        if (view && !view->current_path.empty() && !fs::IsVirtualPath(view->current_path)) {
            if (!file_sources && view->net_readonly) return RejectDropTarget(s);
            s.dropDestDir = view->current_path;
            destName = BaseName(view->current_path);
        }
    } else if (((hit.region == ui::HitTestResult::FavoritesBarItem ||
                 hit.region == ui::HitTestResult::FavoritesBarChevron) && hit.index < 0) ||
               ((hit.region == ui::HitTestResult::SidebarItem ||
                 hit.region == ui::HitTestResult::SidebarItemExpand) && hit.path == app::MakeStarredPath())) {
        if (!file_sources || HasNonPinnableTempOrPlaceholder(s, sources)) return RejectDropTarget(s);
        // Both favorites entry points add references; neither moves source files.
        s.springRow = -1;
        s.dropFavoriteAdd = true;
        s.dropBadge = l10n::Get(l10n::StringId::FavoritesBarDropAdd).c_str();
        s.dropBadgeX = (float)pt.x;
        s.dropBadgeY = (float)pt.y;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        if (allowed & DROPEFFECT_LINK) return DROPEFFECT_LINK;
        if (allowed & DROPEFFECT_COPY) return DROPEFFECT_COPY;
        return DROPEFFECT_NONE;
    } else if (hit.region == ui::HitTestResult::FavoritesBarItem ||
               hit.region == ui::HitTestResult::FavoritesBarChevron) {
        // A group takes folders: they get starred into it (files cannot join
        // a group, and a menu cannot open during the drag).
        if (const std::wstring group = FavoritesBarGroupAt(s, hit); !group.empty()) {
            if (!file_sources || HasNonPinnableTempOrPlaceholder(s, sources)) return RejectDropTarget(s);
            s.springRow = -1;
            const app::StarredGroup* info = s.places.FindStarredGroup(group);
            bool any_folder = false;
            for (const auto& source : sources) {
                const DWORD attrs = DragSourceAttrs(s, source);
                any_folder = any_folder || (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY));
            }
            s.dropBadgeX = (float)pt.x;
            s.dropBadgeY = (float)pt.y;
            if (!any_folder || !info) {
                s.dropBadge = l10n::Get(l10n::StringId::FavoritesBarNotFolder).c_str();
                InvalidateRect(s.hwnd, nullptr, FALSE);
                return DROPEFFECT_NONE;
            }
            SetFavoritesBarDropGroup(group);
            s.dropFavorite = hit.index;
            wchar_t badge[256]{};
            swprintf_s(badge, l10n::Get(l10n::StringId::FavoritesBarDropGroupFormat).c_str(), info->name.c_str());
            s.dropBadge = badge;
            InvalidateRect(s.hwnd, nullptr, FALSE);
            if (allowed & DROPEFFECT_LINK) return DROPEFFECT_LINK;
            if (allowed & DROPEFFECT_COPY) return DROPEFFECT_COPY;
            return DROPEFFECT_NONE;
        }
        // A favorite folder takes the drop like a breadcrumb; a file does not.
        bool offline = false;
        const std::wstring folder = FavoritesBarDropFolder(s, hit, &offline);
        // Spring-loaded like a folder row (ui.md §7.8): resting 800ms on it
        // opens it here, Esc goes back. springRow holds bar entries below -1.
        const int spring_key = -2 - hit.index;
        if (folder.empty() || (!bandizip_fast && ui::DropIntoOwnFolder(sources, folder))) {
            s.springRow = -1;
        } else if (s.springRow != spring_key) {
            s.springRow = spring_key;
            s.springStart = GetTickCount64();
        } else if (GetTickCount64() - s.springStart >= 800) {
            s.springEntered = true;
            s.springRow = -1;
            NavigateTo(s, folder);
            return DROPEFFECT_NONE;
        }
        if (folder.empty()) {
            if (bandizip_fast) return RejectDropTarget(s);
            s.dropBadge = l10n::Get(offline ? l10n::StringId::FavoritesBarUnreachable
                                            : l10n::StringId::FavoritesBarNotFolder).c_str();
            s.dropBadgeX = (float)pt.x;
            s.dropBadgeY = (float)pt.y;
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_NONE;
        }
        s.dropDestDir = folder;
        s.dropFavorite = hit.index;
        destName = BaseName(folder);
    } else if (hit.region == ui::HitTestResult::DropParent || hit.region == ui::HitTestResult::NavUp) {
        if (tab->current_path.empty() || fs::IsVirtualPath(tab->current_path))
            return bandizip_fast ? RejectDropTarget(s) : DROPEFFECT_NONE;
        const std::wstring parent = fs::ParentPath(tab->current_path);
        if (parent.empty() || parent == tab->current_path || fs::IsVirtualPath(parent))
            return bandizip_fast ? RejectDropTarget(s) : DROPEFFECT_NONE;
        s.dropDestDir = parent;
        s.dropParent = true;
        s.dropPaneIndex = hit.pane_index;
        destName = BaseName(parent);
        constexpr int parent_key = -1000000;
        if (s.springRow != parent_key) {
            s.springRow = parent_key;
            s.springStart = GetTickCount64();
        } else if (GetTickCount64() - s.springStart >= 800) {
            s.springEntered = true;
            s.springRow = -1;
            if (hitPane && hitPane != s.pane) FocusPane(s, hitPane);
            NavigateTo(s, parent);
            return DROPEFFECT_NONE;
        }
    } else if (hit.region == ui::HitTestResult::BreadcrumbSegment && !hit.path.empty()) {
        s.dropDestDir = hit.path;
        s.dropBreadcrumb = hit.index;
        destName = BaseName(hit.path);
        s.springRow = -1;
    } else if ((hit.region == ui::HitTestResult::SidebarHeader ||
                hit.region == ui::HitTestResult::SidebarHeaderAction) &&
               hit.index >= 0 && hit.index < static_cast<int>(vm.sidebar.size()) &&
               vm.sidebar[static_cast<size_t>(hit.index)].add_action ==
                   ui::SidebarAddAction::AddQuickAccess) {
        if (!file_sources || HasNonPinnableTempOrPlaceholder(s, sources)) return RejectDropTarget(s);
        // Folders dropped on the Quick access header (or its +) get pinned,
        // as in Explorer. Pinned rows themselves stay move/copy targets.
        s.springRow = -1;
        if (HeaderDropHint(s, sources).empty()) {
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_NONE;
        }
        s.dropQuickAccess = true;
        s.dropBadge = l10n::Get(l10n::StringId::PinQuickAccess).c_str();
        s.dropBadgeX = (float)pt.x;
        s.dropBadgeY = (float)pt.y;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        if (allowed & DROPEFFECT_LINK) return DROPEFFECT_LINK;
        if (allowed & DROPEFFECT_COPY) return DROPEFFECT_COPY;
        return DROPEFFECT_NONE;
    } else if (hit.region == ui::HitTestResult::SidebarItem && !hit.path.empty()) {
        if (hit.path.starts_with(L"pulse:tag:")) {
            if (!file_sources) return RejectDropTarget(s);
            if (!(allowed & DROPEFFECT_COPY)) return DROPEFFECT_NONE;
            s.dropDestDir = hit.path;
            s.dropSidebar = hit.index;
            destName.clear();
            s.springRow = -1;
            s.dropBadge = l10n::Get(l10n::StringId::DropTag).c_str();
            s.dropBadgeX = (float)pt.x;
            s.dropBadgeY = (float)pt.y;
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_COPY;
        }
        if (hit.path.starts_with(L"pulse:workspace:")) {
            std::wstring kind, rest;
            app::ParsePulsePath(hit.path, &kind, &rest);
            int wi = _wtoi(rest.c_str());
            if (wi >= 0 && wi < static_cast<int>(s.places.workspaces.size()))
                s.dropDestDir = s.places.workspaces[static_cast<size_t>(wi)].root;
            else
                s.dropDestDir.clear();
        } else if (hit.path.starts_with(L"pulse:")) {
            s.dropDestDir.clear();
        } else {
            s.dropDestDir = hit.path;
        }
        s.dropSidebar = hit.index;
        destName = BaseName(s.dropDestDir.empty() ? hit.path : s.dropDestDir);
        const int sidebar_key = -2000000 - hit.index;
        if (s.dropDestDir.empty() || (!bandizip_fast && ui::DropIntoOwnFolder(sources, s.dropDestDir))) s.springRow = -1;
        else if (s.springRow != sidebar_key) {
            s.springRow = sidebar_key;
            s.springStart = GetTickCount64();
        } else if (GetTickCount64() - s.springStart >= 800) {
            s.springEntered = true;
            s.springRow = -1;
            NavigateTo(s, s.dropDestDir);
            return DROPEFFECT_NONE;
        }
    } else if (hit.pane_index >= 0 &&
               PointOnPaneHeader(s, vm, hit.pane_index,
                                 static_cast<float>(pt.x), static_cast<float>(pt.y))) {
        if (!file_sources && tab->net_readonly) return RejectDropTarget(s);
        // The title is the same transfer destination as this pane's background.
        // Folder sources must not turn a mixed transfer into navigation.
        s.dropDestDir = tab->current_path;
        s.dropPaneIndex = hit.pane_index;
        destName = BaseName(tab->current_path);
        s.springRow = -1;
    } else if (hit.pane_index >= 0 ||
               hit.region == ui::HitTestResult::Row ||
               hit.region == ui::HitTestResult::Pane ||
               hit.region == ui::HitTestResult::PaneHeader ||
               hit.region == ui::HitTestResult::ColumnHeader ||
               hit.region == ui::HitTestResult::FilterBox ||
               (hit.region == ui::HitTestResult::Scrollbar && hit.sub_index != 3)) {
        if (!file_sources && tab->net_readonly) return RejectDropTarget(s);
        s.dropDestDir = tab->current_path;
        s.dropPaneIndex = hit.pane_index;
        destName = BaseName(tab->current_path);
        s.springRow = -1;
    }
    // Tray zone: bottom card of the sidebar = staging, not a move.
    D2D1_RECT_F sb = s.renderer.SidebarRect(rect.right, rect.bottom);
    if (file_sources && s.dropDestDir.empty() && pt.x >= sb.left && pt.x < sb.right &&
        !s.trayDragOut && !FloatingShelfDragActive(s)) {
        ui::WindowViewModel trayVm = BuildVm(s);
        D2D1_RECT_F trayRc = s.renderer.StagingTrayRect(trayVm, rect.right, rect.bottom);
        if (pt.x >= trayRc.left && pt.x < trayRc.right &&
            pt.y >= trayRc.top && pt.y < trayRc.bottom) {
            if (!(allowed & DROPEFFECT_COPY)) return DROPEFFECT_NONE;
            s.dropTray = true;
            s.springRow = -1;
            // Sidebar v3 chip row: another shelf or ＋ 新架 (the halves' mode
            // still applies; Shift = move).
            s.dropTrayShelf = 0;
            if (hit.region == ui::HitTestResult::TrayShelf &&
                (hit.index == static_cast<int>(ui::TrayShelfHit::DropShelfChip) ||
                 hit.index == static_cast<int>(ui::TrayShelfHit::DropNewShelf)))
                s.dropTrayShelf = hit.sub_index;
            // Left half stages a copy batch, right half a move batch; Shift
            // flips the half under the cursor. The source is never touched
            // here, so the OLE effect stays COPY. On a chip only Shift moves.
            const bool right_half = s.dropTrayShelf == 0 && pt.x >= (trayRc.left + trayRc.right) * 0.5f;
            const bool stage_move = (right_half != shift) && (allowed & DROPEFFECT_MOVE) != 0;
            s.dropTrayMove = stage_move;
            s.dropBadge = l10n::Get(stage_move ? l10n::StringId::TrayGhostMove
                                               : l10n::StringId::TrayGhostCopy).c_str();
            s.dropBadgeMove = stage_move;
            s.dropBadgeX = (float)pt.x;
            s.dropBadgeY = (float)pt.y;
            InvalidateRect(s.hwnd, nullptr, FALSE);
            return DROPEFFECT_COPY; // staging never moves the source
        }
    }
    if (s.dropDestDir.empty()) {
        if (bandizip_fast) return RejectDropTarget(s);
        if (!hit.path.empty() && fs::IsVirtualPath(hit.path))
            s.dropBadge = l10n::Get(l10n::StringId::DragHintNoTarget);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_NONE;
    }
    if (bandizip_fast) {
        // Bandizip Fast Drag & Drop publishes a physical directory path through
        // its shared memory channel; virtual views, archives, MTP devices,
        // bare UNC servers, offline network tabs, and overlong paths are rejected.
        if (fs::IsVirtualPath(s.dropDestDir) || IsVfsFolder(s.dropDestDir) ||
            DeviceDropFolder(s.dropDestDir) || app::IsUncServerRoot(s.dropDestDir) ||
            IsReadonlyNetworkTabPath(s, s.dropDestDir) ||
            (tab->net_readonly && path::EqualInsensitive(fs::NormalizePath(tab->current_path),
                                                         fs::NormalizePath(s.dropDestDir)))) {
            return RejectDropTarget(s);
        }
        const std::wstring normalized = ui::NormalizeBandizipDropPath(s.dropDestDir);
        if (normalized.empty()) return RejectDropTarget(s);
        s.dropDestDir = normalized;
        if (destName.empty()) destName = BaseName(normalized);
        if (destName.empty()) {
            s.dropBadge = l10n::Get(l10n::StringId::DropCopy) + normalized;
        } else {
            wchar_t badge[2048]{};
            swprintf_s(badge, l10n::Get(l10n::StringId::DragHintCopyFormat).c_str(), destName.c_str());
            s.dropBadge = badge;
        }
        s.dropBadgeMove = false;
        s.dropBadgeX = static_cast<float>(pt.x);
        s.dropBadgeY = static_cast<float>(pt.y);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_COPY;
    }
    // A combined tag view takes a drop as its 且 tags (none: no drop).
    if (s.dropDestDir.starts_with(L"pulse:tags:")) {
        if (!file_sources || !(allowed & DROPEFFECT_COPY) || !TagViewDropTags(s, s.dropDestDir, nullptr))
            return RejectDropTarget(s);
        s.dropBadge = l10n::Get(l10n::StringId::DropTag).c_str();
        s.dropBadgeX = (float)pt.x;
        s.dropBadgeY = (float)pt.y;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_COPY;
    }
    // A view with no folder behind it (search results, Recent, This PC, the
    // Recycle Bin) takes nothing: show "no drop" rather than a copy badge for
    // a drop that DropExecute refuses. Tag views take tags; a writable phone
    // folder takes files through the shell.
    if (IsVfsFolder(s.dropDestDir)) {
        // Into an archive (7z / zip / tar): the files are added, always as a
        // copy. Other formats, phone items and archive rows take nothing.
        if (!file_sources || !VfsWritable(s.dropDestDir) || ShellItemDrag(sources) || !(allowed & DROPEFFECT_COPY) ||
            std::any_of(sources.begin(), sources.end(), [](const std::wstring& p) { return IsVfsFolder(p); }))
            return RejectDropTarget(s);
        wchar_t badge[2048]{};
        swprintf_s(badge, l10n::Get(l10n::StringId::DragHintCopyFormat).c_str(), destName.c_str());
        s.dropBadge = badge;
        s.dropBadgeMove = false;
        s.dropBadgeX = (float)pt.x;
        s.dropBadgeY = (float)pt.y;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_COPY;
    }
    if (fs::IsVirtualPath(s.dropDestDir) && !s.dropDestDir.starts_with(L"pulse:tag:") &&
        !DeviceDropFolder(s.dropDestDir)) {
        return RejectDropTarget(s);
    }
    // A folder released on its own row (or into its own subtree) is not a
    // target: Explorer shows "no drop" there, and the move would fail.
    if (!s.dropDestDir.starts_with(L"pulse:") && ui::DropIntoOwnFolder(sources, s.dropDestDir)) {
        s.dropRow = -1;
        s.dropPaneIndex = -1;
        s.dropBreadcrumb = -1;
        s.dropSidebar = -1;
        s.dropFavorite = -1;
        s.dropDestDir.clear();
        s.dropBadge = l10n::Get(l10n::StringId::DragDropIntoSelf);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_NONE;
    }

    const bool already_here = !ShellItemDrag(sources) && std::all_of(sources.begin(), sources.end(), [&](const auto& source) {
        return _wcsicmp(path::StripExtendedPathPrefix(fs::ParentPath(source)).c_str(),
            path::StripExtendedPathPrefix(s.dropDestDir).c_str()) == 0;
    });
    DWORD effect = layout_drop ? ((key_state & MK_SHIFT) ? DROPEFFECT_MOVE : DROPEFFECT_COPY) & allowed
        : FolderDropEffect(key_state, sources, s.dropDestDir, allowed, preferred_effect);
    // Negotiate this before painting the badge and before returning an OLE effect.
    // A MOVE reply could authorize the source application to remove its copy.
    if (!fs::IsVirtualPath(s.dropDestDir))
        effect = ops::PortableDropEffect(effect, allowed, sources, s.dropDestDir);
    const bool from_temp = file_sources && IsExternalTemporaryDrop(s, sources);
    if (from_temp && effect == DROPEFFECT_MOVE && (allowed & DROPEFFECT_COPY) &&
        (key_state & MK_SHIFT) == 0 && preferred_effect != DROPEFFECT_MOVE) {
        effect = DROPEFFECT_COPY;
    }
    if (already_here && effect == DROPEFFECT_MOVE) {
        wchar_t badge[1024]{};
        swprintf_s(badge, l10n::Get(l10n::StringId::DragDropAlreadyHereFormat).c_str(), destName.c_str());
        s.dropBadge = badge;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_NONE;
    }
    if (effect == DROPEFFECT_NONE) return RejectDropTarget(s);
    if (effect == DROPEFFECT_LINK) {
        s.dropBadge = l10n::Get(l10n::StringId::DropLink) + L"「" + destName + L"」";
    } else {
        wchar_t badge[2048]{};
        swprintf_s(badge, l10n::Get(effect == DROPEFFECT_MOVE ? l10n::StringId::DragHintMoveFormat :
            l10n::StringId::DragHintCopyFormat).c_str(), destName.c_str());
        s.dropBadge = badge;
        const auto source_volume = ui::VolumeRoot(sources.front());
        const auto target_volume = ui::VolumeRoot(s.dropDestDir);
        const bool cross_volume = !source_volume.empty() && !target_volume.empty() &&
            _wcsicmp(source_volume.c_str(), target_volume.c_str()) != 0;
        if (effect == DROPEFFECT_MOVE)
            s.dropBadge += std::wstring(1, L'\t') + l10n::Get(l10n::StringId::DragHintCtrlCopy);
        else if (cross_volume)
            s.dropBadge += std::wstring(1, L'\t') + l10n::Get(l10n::StringId::DragHintCrossVolume);
    }
    s.dropBadgeMove = effect == DROPEFFECT_MOVE;
    s.dropBadgeX = (float)pt.x;
    s.dropBadgeY = (float)pt.y;
    InvalidateRect(s.hwnd, nullptr, FALSE);
    return effect;
}

// Alt-drop (or Ctrl+Shift, Explorer's keys): a shortcut to each item in
// `dest`, named "<name> - 快捷方式.lnk" and numbered when that is taken;
// nothing is copied or moved. True when at least one was created.
static bool CreateDropShortcuts(AppState& s, const std::vector<std::wstring>& sources,
                                const std::wstring& dest) {
    const std::wstring dir = path::StripExtendedPathPrefix(fs::NormalizePath(dest));
    size_t created = 0, failed = 0;
    for (const auto& source : sources) {
        if (source.empty() || fs::IsVirtualPath(source)) continue;
        const std::wstring target = path::StripExtendedPathPrefix(fs::NormalizePath(source));
        std::wstring name = fs::StripLnkSuffix(BaseName(target));
        if (name.empty() && target.size() >= 2 && target[1] == L':') name = target.substr(0, 1);
        if (name.empty()) { ++failed; continue; }
        wchar_t base[MAX_PATH]{};
        swprintf_s(base, l10n::Get(l10n::StringId::ShortcutNameFormat).c_str(), name.c_str());
        std::wstring file = dir + L"\\" + base + L".lnk";
        for (int n = 2; GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES && n < 1000; ++n)
            file = dir + L"\\" + base + L" (" + std::to_wstring(n) + L").lnk";
        IShellLinkW* link = nullptr;
        bool ok = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(&link)));
        if (ok) {
            ok = SUCCEEDED(link->SetPath(target.c_str()));
            const DWORD attrs = GetFileAttributesW(target.c_str());
            if (ok && attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                link->SetWorkingDirectory(fs::ParentPath(target).c_str());
            IPersistFile* persist = nullptr;
            ok = ok && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persist)));
            ok = ok && SUCCEEDED(persist->Save(file.c_str(), TRUE));
            if (persist) persist->Release();
            link->Release();
        }
        ok ? ++created : ++failed;
    }
    if (failed && s.hwnd)
        s.notification_toast.ShowError(s.hwnd, l10n::Get(l10n::StringId::CannotCreateShortcut),
                                       l10n::Get(l10n::StringId::OperationFailedMessage));
    return created > 0;
}

// The effect of a drop into a folder: Alt or Ctrl+Shift links (shortcuts in
// the folder) when the source allows it, otherwise Ctrl copies, Shift moves.
static DWORD FolderDropEffect(DWORD key_state, const std::vector<std::wstring>& sources,
                              const std::wstring& dest, DWORD allowed, DWORD preferred_effect) {
    const bool link = (key_state & MK_ALT) != 0 ||
        ((key_state & MK_CONTROL) != 0 && (key_state & MK_SHIFT) != 0);
    if (link && (allowed & DROPEFFECT_LINK) && !dest.empty() && !fs::IsVirtualPath(dest) &&
        !ShellItemDrag(sources))
        return DROPEFFECT_LINK;
    return ui::ComputeDropEffect(key_state, sources.front(), dest,
                                 allowed & (DROPEFFECT_COPY | DROPEFFECT_MOVE), preferred_effect);
}

DWORD DropExecute(AppState& s, const std::vector<std::wstring>& sources,
                         POINT pt, DWORD key_state, DWORD allowed,
                         DWORD preferred_effect) {
    SettleDropScroll(s, pt);
    // Resolve once more for the final position.
    // Tray drag-out is copy-only: the staged originals stay where they are.
    if (s.trayDragOut) allowed &= DROPEFFECT_COPY;

    // External archive managers (7-Zip, NanaZip, WinRAR, Bandizip, PeaZip) pass
    // temporary extraction paths in CF_HDROP. Detect them up front so every
    // drop surface (AI panel, sidebar tray, VFS archives, physical folders)
    // aborts silently when cancelled/wrong-password and stages before returning.
    const bool external_drag = !g_internal_drag && !s.trayDragOut && !FloatingShelfDragActive(s) &&
        !ShellItemDrag(sources);
    const std::wstring temp_dir = external_drag ? app::TempDirectory() : std::wstring();
    const std::wstring raw_temp_dir = external_drag ? common::RawTempDirectory() : std::wstring();
    const std::wstring stage_root = external_drag ? app::DropStageRoot() : std::wstring();
    const bool from_temp = external_drag &&
        common::AreAllExternalTempPaths(sources, temp_dir, raw_temp_dir, stage_root);

    auto cancelled_temp_drop = [&] {
        if (!from_temp || !common::AllPathsMissingOnDisk(sources)) return false;
        const auto lost = std::find_if(sources.begin(), sources.end(), common::IsVmwareTransferPath);
        if (lost != sources.end() && (allowed & DROPEFFECT_COPY) && !(key_state & (MK_SHIFT | MK_ALT)) &&
            ((key_state & MK_CONTROL) || preferred_effect != DROPEFFECT_MOVE)) {
            wchar_t error[128]{};
            swprintf_s(error, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), static_cast<DWORD>(ERROR_FILE_NOT_FOUND));
            s.notification_toast.Show(s.hwnd, l10n::Get(l10n::StringId::OpCopyFailed),
                *lost + L"\n" + error, false);
            s.notification_toast.SetKind(ui::fluent::InfoBarKind::Error);
        }
        return true;
    };

    if (!ShellItemDrag(sources) && s.aiAssistant.open && !sources.empty() &&
        s.renderer.AiPanel().Contains(static_cast<float>(pt.x), static_cast<float>(pt.y))) {
        if (cancelled_temp_drop()) {
            ClearDropFeedback(s);
            return DROPEFFECT_NONE;
        }
        std::vector<std::wstring> ai_sources;
        if (!StageExternalSourcesOrReport(s, sources, external_drag, temp_dir, stage_root,
                                          false, DROPEFFECT_COPY, ai_sources)) {
            ClearDropFeedback(s);
            return DROPEFFECT_NONE;
        }
        if (AiAssistantDrop(s, ai_sources, pt)) {
            ClearDropFeedback(s);
            return DROPEFFECT_COPY;
        }
    }
    DWORD effect = ResolveDropTarget(s, sources, pt, key_state, allowed, preferred_effect);
    std::wstring dest = s.dropDestDir;
    const std::wstring launch_program = s.dropLaunchProgram;
    const std::wstring launch_shortcut = s.dropLaunchShortcut;
    bool tray = s.dropTray;
    const bool tray_move = s.dropTrayMove;
    const int tray_shelf = s.dropTrayShelf;
    const int drop_pane = s.dropPaneIndex;
    const bool pin_quick_access = s.dropQuickAccess;
    const bool add_favorite = s.dropFavoriteAdd;
    const std::wstring add_group = FavoritesBarDropGroup();
    const int toolbar_app = s.dropToolbarApp;
    const bool toolbar_pin = s.dropToolbarPin;
    const std::wstring toolbar_program = s.toolbarDropProgram;
    ClearDropFeedback(s);
    s.springEntered = false;
    if (effect == DROPEFFECT_NONE || !(effect & allowed)) return DROPEFFECT_NONE;

    if (cancelled_temp_drop()) return DROPEFFECT_NONE;

    if (toolbar_pin) {
        // A program dropped on the label joins the pinned apps; a shortcut
        // only when it starts a program.
        const app::ToolbarAppInfo info = app::DescribeToolbarAppNow(toolbar_program);
        if (info.exe.empty() || !ui::IsDropLaunchProgram(info.exe)) return DROPEFFECT_NONE;
        PinToolbarApp(s, toolbar_program);
        return effect;   // nothing is copied; the source keeps its file
    }
    if (toolbar_app >= 0) {
        // Shift hands over every item, also types the app does not list.
        DropOnToolbarApp(s, static_cast<size_t>(toolbar_app), sources, (key_state & MK_SHIFT) != 0);
        return effect;
    }

    if (!launch_program.empty() && !launch_shortcut.empty()) {
        // Dropped on a program's shortcut: started as the shortcut would be,
        // its own arguments before the items (read on the ops open thread).
        s.ops.OpenShortcutProgram(launch_shortcut, launch_program, ui::DropLaunchArguments(sources));
        return effect;
    }
    if (!launch_program.empty()) {
        // Launched on the ops open thread, in the program's own folder.
        std::wstring folder = fs::ParentPath(fs::NormalizePath(launch_program));
        s.ops.OpenProgramIn(launch_program, folder, ui::DropLaunchArguments(sources));
        return effect;
    }

    if (!add_group.empty()) {
        // Dropped on a 收藏栏 group: its folders are starred into it (a starred
        // one moves there).
        bool changed = false;
        for (const auto& source : sources) {
            const DWORD attrs = GetFileAttributesW(source.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (!s.places.IsStarred(source)) ToggleStarred(s, source, app::PlaceItemKind::Folder);
            changed = s.places.SetStarredItemGroup(source, add_group) || changed;
        }
        if (changed) RefreshStarredViews(s);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return changed ? effect : DROPEFFECT_NONE;  // nothing is copied
    }
    if (add_favorite) {
        // Dropped on the 收藏栏's empty part: starred (already starred stays).
        bool added = false;
        for (const auto& source : sources) {
            const DWORD attrs = GetFileAttributesW(source.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || s.places.IsStarred(source)) continue;
            ToggleStarred(s, source, (attrs & FILE_ATTRIBUTE_DIRECTORY) ? app::PlaceItemKind::Folder
                                                                        : app::PlaceItemKind::File);
            added = true;
        }
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return added ? effect : DROPEFFECT_NONE;  // nothing is copied; the source keeps its files
    }

    if (pin_quick_access) {
        std::vector<std::wstring> folders;
        for (const auto& source : sources) {
            const DWORD attrs = GetFileAttributesW(source.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                folders.push_back(fs::NormalizePath(source));
            } else if (ui::LooksLikeFolderShortcut(source)) {
                std::wstring target = ResolveHeaderDropFolder({source});
                if (!target.empty()) folders.push_back(std::move(target));
            }
        }
        if (folders.empty()) return DROPEFFECT_NONE;
        s.places.SetQuickAccessPinned(folders, true);
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return effect;  // nothing is copied; the source keeps its files
    }

    if (tray) {
        // Staging leaves the clipboard alone; the half sets the release mode.
        std::vector<std::wstring> tray_sources;
        if (!StageExternalSourcesOrReport(s, sources, external_drag, temp_dir, stage_root,
                                          false, DROPEFFECT_COPY, tray_sources)) {
            return DROPEFFECT_NONE;
        }
        if (tray_shelf == 2 || tray_shelf >= 10) StagePathsToShelf(s, tray_sources, tray_shelf, tray_move);
        else StagePaths(s, tray_sources, tray_move);
        return DROPEFFECT_COPY;
    }
    if (dest.starts_with(L"pulse:tags:")) {
        std::vector<std::wstring> tag_ids;
        if (!TagViewDropTags(s, dest, &tag_ids)) return DROPEFFECT_NONE;
        ApplyDropTags(s, tag_ids, sources);
        return DROPEFFECT_COPY;
    }
    if (dest.starts_with(L"pulse:tag:")) {
        std::wstring kind, rest;
        app::ParsePulsePath(dest, &kind, &rest);
        const int ti = s.places.FindTagIndex(s.places.ResolveTagRef(rest));
        if (ti >= 0) ApplyDropTags(s, {s.places.tags[static_cast<size_t>(ti)].id}, sources);
        return DROPEFFECT_COPY;
    }
    if (effect == DROPEFFECT_LINK && !dest.empty() && !fs::IsVirtualPath(dest) && (allowed & DROPEFFECT_LINK)) {
        // Alt / Ctrl+Shift: shortcuts in dest; the source keeps its items.
        if (!CreateDropShortcuts(s, sources, dest)) return DROPEFFECT_NONE;
        InvalidateRect(s.hwnd, nullptr, FALSE);
        return DROPEFFECT_LINK;
    }
    const bool device_dest = DeviceDropFolder(dest);
    if ((device_dest || ShellItemDrag(sources)) && (effect == DROPEFFECT_COPY || effect == DROPEFFECT_MOVE) &&
        (effect & allowed)) {
        // Into a phone, or a phone's items into a folder: a Pulse task run by
        // Explorer's engine (WPD), with Pulse's progress and conflict dialog.
        // The source never deletes: a move is reported as optimized (the
        // task moves the items itself).
        if (!device_dest && (dest.empty() || fs::IsVirtualPath(dest))) return DROPEFFECT_NONE;
        if (ui::DropIntoOwnFolder(sources, dest)) return DROPEFFECT_NONE;
        uint64_t task = 0;
        if (!SubmitDeviceTransfer(s, sources, dest, effect == DROPEFFECT_MOVE, &task)) {
            // Foreign shell items (not a phone's): the folder's own drop target.
            if (!device_dest) return DROPEFFECT_NONE;
            std::vector<std::wstring> items;
            items.reserve(sources.size() + 1);
            items.push_back(app::DeviceRegistry::Instance().FolderShellId(dest));
            for (const auto& source : sources) items.push_back(ClipboardPath(source));
            if (!s.ops.RunShellVerb(std::move(items), effect == DROPEFFECT_MOVE ? L"drop:move" : L"drop:copy",
                                    true, s.hwnd))
                return DROPEFFECT_NONE;
            return effect;
        }
        if (!device_dest) ArmArrivalSelection(s, nullptr, task, 0);
        return effect;
    }
    if (IsVfsFolder(dest)) {
        if (!(effect & DROPEFFECT_COPY)) return DROPEFFECT_NONE;
        std::vector<std::wstring> vfs_sources;
        if (!StageExternalSourcesOrReport(s, sources, external_drag, temp_dir, stage_root,
                                          false, DROPEFFECT_COPY, vfs_sources)) {
            return DROPEFFECT_NONE;
        }
        return VfsDropInto(s, vfs_sources, dest) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    }
    if (dest.empty() || fs::IsVirtualPath(dest) || !(effect & allowed) ||
        (effect != DROPEFFECT_COPY && effect != DROPEFFECT_MOVE)) return DROPEFFECT_NONE;
    if (FloatingShelfDragActive(s))
        return ReleaseFloatingShelfDrop(s, dest) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    if (ui::DropIntoOwnFolder(sources, dest)) return DROPEFFECT_NONE;

    // Archive managers (7-Zip, NanaZip, WinRAR, Bandizip, PeaZip) drag out of
    // a temporary folder that they delete as soon as the drop returns, while
    // conflicts are resolved later (#55). Copy drops stage temp sources;
    // Shift-move only stages recognized archiver temp extractions so ordinary
    // %TEMP% files moved from Explorer do not leave behind a duplicate link.
    if (from_temp && effect == DROPEFFECT_MOVE && (allowed & DROPEFFECT_COPY) &&
        (key_state & MK_SHIFT) == 0 && preferred_effect != DROPEFFECT_MOVE)
        effect = DROPEFFECT_COPY;
    bool submitted = false;
    uint64_t drop_task = 0;
    auto submit = [&](const std::vector<std::wstring>& prepared) {
        ops::OpRequest req;
        req.type = (effect == DROPEFFECT_MOVE) ? ops::OpType::Move : ops::OpType::Copy;
        req.dest_dir = fs::NormalizePath(dest);
        for (const auto& p : prepared) req.sources.push_back(fs::NormalizePath(p));
        submitted = SubmitWithConflictResolution(s, std::move(req), &drop_task);
    };
    const bool all_archiver_temp = external_drag &&
        common::AreAllArchiverTempPaths(sources, raw_temp_dir, stage_root);
    if (!temp_dir.empty() && (effect == DROPEFFECT_COPY || all_archiver_temp)) {
        const std::wstring stage_temp_dir =
            common::EffectiveTempRootForStage(sources, temp_dir, stage_root, true);
        const auto result = app::SubmitStagedDrop(sources, stage_temp_dir, stage_root, submit);
        if (result.error) {
            wchar_t error[128]{};
            swprintf_s(error, l10n::Get(l10n::StringId::ErrorCodeFormat).c_str(), result.error);
            s.notification_toast.Show(s.hwnd,
                l10n::Get(effect == DROPEFFECT_MOVE ? l10n::StringId::OpMoveFailed : l10n::StringId::OpCopyFailed),
                result.source + L"\n" + error, false);
            s.notification_toast.SetKind(ui::fluent::InfoBarKind::Error);
            return DROPEFFECT_NONE;
        }
    } else submit(sources);
    if (!submitted) return DROPEFFECT_NONE;
    if (s.trayDragOut) RememberTrayDest(s, dest);
    // Dropped into the folder a pane shows: the new rows get selected there.
    {
        const app::Pane* pane = PaneAtSlot(s, drop_pane);
        if (!pane) pane = s.pane;
        const app::Tab* tab = pane ? pane->ActiveTab() : nullptr;
        if (tab && _wcsicmp(fs::NormalizePath(tab->current_path).c_str(), fs::NormalizePath(dest).c_str()) == 0)
            ArmArrivalSelection(s, pane, drop_task, 0);
    }
    // Dropped into the list that shows `dest` (not onto a folder row): the
    // drag's cards wait and land on the new rows once they appear.
    if (g_internal_drag && ui::motion::SystemAnimationsEnabled()) {
        const app::Pane* pane = PaneAtSlot(s, drop_pane);
        const app::Tab* tab = pane ? pane->ActiveTab() : ActiveTab(s);
        if (tab && _wcsicmp(fs::NormalizePath(tab->current_path).c_str(), fs::NormalizePath(dest).c_str()) == 0) {
            s.dragLanding = {};
            s.dragLanding.dir = tab->current_path;
            s.dragLanding.pane = pane ? pane : s.pane;
            for (const auto& p : sources) {
                std::wstring leaf = p;
                while (leaf.size() > 3 && (leaf.back() == L'\\' || leaf.back() == L'/')) leaf.pop_back();
                const size_t slash = leaf.find_last_of(L"\\/");
                s.dragLanding.names.push_back(slash == std::wstring::npos ? leaf : leaf.substr(slash + 1));
            }
            s.dragLanding.since = ui::motion::NowMs();
            ui::ExpectDragLanding();
        }
    }
    return effect;
}

// Starts the modal OLE drag-out for the selected entries.
void StartDragOut(AppState& s) {
    if(DeferContentSelection(s,[](AppState& v){if(GetKeyState(VK_LBUTTON)&0x8000) StartDragOut(v);})) return;
    app::Tab* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || IsRecycleTab(tab)) return;
    const app::SelectionCaps caps = app::ComputeSelectionCaps(*tab, &s.places);
    if (!caps.copy && !caps.cut) return;
    const bool device = IsDeviceTab(tab);
    // A phone's rows drag their shell items (Explorer's MTP data object), so
    // the desktop, Explorer and Pulse's own panes all copy them over WPD.
    // Archive rows are extracted to a staging folder first; those files drag.
    const bool archive = caps.kind == app::SelectionKind::Vfs;
    std::vector<std::wstring> paths = archive ? VfsStageSelectionForDrag(s, *tab)
                                    : device  ? SelectedShellIds(*tab)
                                              : SelectedFullPaths(*tab, true);
    if (paths.empty()) return;
    if (!device)
        for (auto& path : paths) path = ClipboardPath(path);

    s.listSelection.ClearDeferred();
    CancelScrollAnimation(s); // DoDragDrop's modal loop coexists with on-demand render
    g_internal_drag = true;
    if (device) g_drag_device_dir = tab->current_path;
    // A phone's read-only storage (or its root) gives a copy only.
    const DWORD allowed = archive || (device && !caps.cut) ? DROPEFFECT_COPY : DROPEFFECT_COPY | DROPEFFECT_MOVE;
    const std::wstring source_path = tab->current_path;
    SetPaneLayoutDragSource(s.pane);
    app::SetInternalFileDragActive(!device);
    DWORD effect = ui::DoFileDragDrop(paths, allowed, {}, source_path, s.darkMode);
    app::SetInternalFileDragActive(false);
    SetPaneLayoutDragSource(nullptr);
    if (effect == DROPEFFECT_NONE && s.springEntered) {
        s.dragReturnPath = source_path;
        s.dragReturnPaths = paths;
        wchar_t text[1024]{};
        swprintf_s(text, l10n::Get(l10n::StringId::DragDropCancelledFormat).c_str(), BaseName(source_path).c_str());
        s.notification_toast.ShowSnack(s.hwnd, ui::SnackIcon::Undo, text, {},
            {{l10n::Get(l10n::StringId::DragDropReturn), WM_DRAG_RETURN, 0}}, {}, 4500);
    }
    g_internal_drag = false;
    g_drag_device_dir.clear();
    s.springEntered = false;
    ClearDropFeedback(s);
    if (effect == DROPEFFECT_MOVE) {
        // The target took the file; refresh the listing.
        s.store.MarkDirty(tab->current_path);
        RefreshActiveTab(s, RefreshReason::OperationCompleted);
    }
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

// Drags every staged item that still exists out of the tray (other apps,
// panes, sidebar folders). Always a copy, so the tray keeps its items.
// `only` limits the drag to those item ids (open view rows).
void StartTrayDragOut(AppState& s, const std::vector<uint64_t>* only) {
    std::vector<std::wstring> paths;
    for (const auto& batch : s.tray.batches())
        for (const auto& item : batch.items) {
            if (only && std::find(only->begin(), only->end(), item.id) == only->end()) continue;
            if (item.exists)
                paths.push_back(ClipboardPath(item.path));
        }
    if (paths.empty()) return;
    CancelScrollAnimation(s);
    s.trayDragOut = true;
    ui::DoFileDragDrop(paths, DROPEFFECT_COPY, [&s] { return s.springEntered; }, {}, s.darkMode);
    s.trayDragOut = false;
    s.springEntered = false;
    ClearDropFeedback(s);
    InvalidateRect(s.hwnd, nullptr, FALSE);
}

} // namespace pulse
