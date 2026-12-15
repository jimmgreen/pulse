#pragma once
#include "app_runtime.h"

namespace pulse {
std::vector<std::wstring> QuickAccessTargets(const app::Tab* tab, bool background);
void AppendQuickAccessCommand(AppState& s, std::vector<ui::FluentMenuItem>& items,
                              const std::vector<std::wstring>& paths);
bool HandleQuickAccessCommand(AppState& s, int command,
                              const std::vector<std::wstring>& paths);
void ShowQuickAccessMenu(AppState& s, const std::wstring& path, POINT point);
// Header "+" of Quick access: pin the current folder or a picked one.
void ShowQuickAccessAddMenu(AppState& s, POINT point);
// 编辑快速访问: the panel that shows or hides the built-in links, reorders them
// together with the pinned folders, removes pins and adds folders.
void ShowQuickAccessEditor(AppState& s, POINT point);
// Built-in folder links (桌面, 下载, 文档, 图片, 音乐, 视频): 位置 › 更改位置… /
// 还原默认位置, and 管理库… for the ones in a Windows library. The handler
// returns true when `command` was one of these.
void AppendKnownFolderMenu(const AppState& s, std::vector<ui::FluentMenuItem>& items, int builtin);
bool HandleKnownFolderMenuCommand(AppState& s, int command, int builtin, POINT point);
// Layout key of each row of the quick-access sidebar group (see
// MergeQuickAccessOrder); empty for rows that do not move (the Git project row).
std::vector<std::wstring> QuickAccessGroupRowKeys(const AppState& s, const ui::SidebarGroup& group);
// Key of row `item` of sidebar section `section`; empty unless it is a movable
// quick-access row.
std::wstring QuickAccessRowKey(const AppState& s, const ui::WindowViewModel& vm,
                               int section, int item);
// Drops the dragged quick-access row `key` into gap `gap` of the visible rows.
void CommitQuickAccessDrag(AppState& s, const std::wstring& key, size_t gap);
// Resolve both paths against the current order, even if a picker snapshot went stale.
bool MoveQuickAccessRelative(AppState& s, const std::wstring& source,
                             const std::wstring& anchor, bool after);
enum class ShortcutDragSource { QuickAccess, FavoriteFolder, FavoriteFile };
bool IsQuickAccessDropArea(const ui::HitTestResult& hit);
// These consume collection targets even when the shortcut is ineligible or
// already present. A rejected cross-drop must never fall through to reorder/remove.
bool PreviewShortcutCrossDrop(AppState& s, ShortcutDragSource source, const std::wstring& path,
                              const ui::HitTestResult& hit, POINT client);
bool CommitShortcutCrossDrop(AppState& s, ShortcutDragSource source, const std::wstring& path,
                             const ui::HitTestResult& hit);
ui::HitTestResult HitShortcutCrossDrop(AppState& s, POINT client);
void ClearShortcutCrossDropHint(AppState& s);
// Right-click on a workspace row: open, refresh its saved layout, unpin.
void MoveWorkspace(AppState& s, int index, int to_index);
void UpdateWorkspaceFromCurrent(AppState& s, int index);
inline constexpr UINT kUndoWorkspaceRemovalMessage = WM_APP + 0x3B1;
void ClearWorkspaceActions(AppState& s);
void RenameWorkspace(AppState& s, int index);
void RemoveWorkspaceWithUndo(AppState& s, int index);
void UndoWorkspaceRemoval(AppState& s);
std::vector<ui::FluentMenuItem> BuildWorkspaceMenuItems(AppState& s, int index);
std::vector<ui::FluentMenuItem> BuildWorkspacePaneMenuItems(const AppState& s, int workspace, int pane);
void ShowWorkspacePaneMenu(AppState& s, int workspace, int pane, POINT point);
void ShowWorkspaceMenu(AppState& s, int index, POINT point);
// Handle a right-click on a Pulse pin or a Windows-imported network location.
bool ShowNetworkPlaceMenu(AppState& s, const std::wstring& path, POINT point);
}
