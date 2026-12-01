// sidebar_tree.h — Folder tree in the sidebar, as in File Explorer's
// navigation pane: a chevron on folder rows (quick access, favorites,
// OneDrive, drives, network places, a workspace's frequent folders) opens
// their subfolders underneath, level by level. Listings go through the
// shared worker and snapshot store; nothing is read on the UI thread.
#pragma once
#include "app_runtime.h"

namespace pulse {

// Inserts the subfolders of open rows into the built sidebar and starts
// listing folders opened since the last call. Called from BuildVm.
void ApplySidebarFolderTree(AppState& s, ui::WindowViewModel& vm);

// Chevron on a sidebar row of `section`. False when the row is no folder
// (the caller keeps its own meaning for the chevron).
bool ToggleSidebarFolderTree(AppState& s, int section, const std::wstring& path);

// The row a sidebar hit landed on, when the folder tree added it.
const ui::SidebarItem* SidebarTreeRow(const ui::WindowViewModel& vm, const ui::HitTestResult& hit);

// A press on a row the tree added that is not a folder (loading, failed,
// "show more"). True when consumed.
bool PressSidebarTreePlaceholder(AppState& s, const ui::SidebarItem& row);

// Every worker result, before pane handling.
void NoteSidebarTreeResult(AppState& s, const app::WorkResult& res, bool again);

} // namespace pulse
