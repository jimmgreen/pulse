// jump_list.h - an app's own jump list for its Dock menu: what the Windows taskbar shows when its icon is
// right-clicked (pinned places, recent files, VS Code's recent workspaces, a browser's 新建无痕窗口 and other
// tasks).
//
// Windows keeps it in two files per app under the Recent folder:
//   AutomaticDestinations\<hash>.automaticDestinations-ms  (an OLE compound file; its DestList stream holds the
//                                                            recent and pinned entries)
//   CustomDestinations\<hash>.customDestinations-ms       (the app's categories: named, known, tasks)
// The file name is a hash of the AppUserModelID that the shell does not publish, so the files are told apart by
// their contents. Reading them all is too slow for a click: a worker thread indexes them once (StartJumpListIndex)
// and the click looks the app up. A path on a network share is never asked about: an unreachable server answers
// GetFileAttributes after the SMB timeout (21 s seen), which would freeze the menu.
//
// After Atrium Desktop's native/core/shell/jump_list.cpp (MIT, wynter-yaxley and contributors).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace pulse::desktop::live {

// One row of the jump list.
struct JumpItem {
    std::wstring name;     // what the menu shows
    std::wstring target;   // the file or folder the entry points at
    std::wstring program;  // the program the entry starts (empty: open `target`)
    std::wstring args;     // arguments for `program`
    std::wstring work_dir; // a task's working directory
    bool folder = false;
};

enum class JumpSectionKind : uint8_t { Pinned, Custom, Recent, Frequent, Tasks, Folders, Workspaces };

struct JumpSection {
    JumpSectionKind kind = JumpSectionKind::Custom;
    std::wstring title;  // the app's own title (Custom); empty for the others, whose title the menu localises
    std::vector<JumpItem> items;
};

// Sections in the taskbar's order: pinned, the app's categories (or the automatic recent list when it registered
// none), tasks. Falls back to the shell's document lists of the AppUserModelID when no file is known. Empty when
// the app has no jump list. `exe_path` is the program itself (not a shortcut); `app_id` may be empty.
std::vector<JumpSection> LoadJumpSections(const std::wstring& app_id, const std::wstring& exe_path);

// The AppUserModelID Windows files the app's jump list under: the shortcut's or program's
// System.AppUserModel.ID, else the one set on the app's window, else its package's; explorer.exe has a fixed one; any other program
// the one Windows derives from its path (ImplicitAppId).
std::wstring ImplicitAppId(const std::wstring& exe_path);
std::wstring ResolveJumpAppId(const std::wstring& aumid, const std::wstring& launch_path, HWND window);

// The program a shortcut starts (the path itself for anything else).
std::wstring ResolveShortcutProgram(const std::wstring& path);

// Starts indexing the profile's jump list files on a worker thread (once; again when the index is a minute old
// and an app was not found in it).
void StartJumpListIndex();

// True when a path lives on a network share (or a drive letter mapped to one): never wait on it.
bool IsRemotePath(const std::wstring& path);

// Pure buffer parsers, exposed for the unit test.
struct LinkStrings {
    std::wstring name, relative, work_dir, args;
};
struct DestEntry {
    std::wstring path;
    int pin = 0;          // >0: pinned, in this order
    int64_t last = 0;     // FILETIME of the last use
};
bool ParseLinkStrings(const BYTE* data, size_t size, LinkStrings& out);
std::vector<DestEntry> ParseDestList(const std::vector<BYTE>& raw);
bool IsWorkspaceFile(const std::wstring& path);

} // namespace pulse::desktop::live
