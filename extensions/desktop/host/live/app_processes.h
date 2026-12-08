// app_processes.h - 强制退出 for a Dock app: end its processes, and with them the background helpers it started
// from its own folder (an updater, a crash reporter, a web helper). Programs it started from anywhere else keep
// running: a game started from its launcher, a server started from an editor's terminal. A child with a window
// of its own is a program the user started, not a helper, and is left alone too (a Steam game sits inside
// Steam's own folder, under steamapps, so the folder alone cannot tell); so is anything in a Steam library.
//
// Shared Windows hosts (explorer, ApplicationFrameHost, RuntimeBroker, dllhost, svchost) are never ended as if
// they were an app, and an app's folder is never one shared by many programs (Program Files itself, System32,
// the profile, AppData, Temp, a drive's root).
//
// After Atrium Desktop's native/core/shell/app_processes.cpp (MIT, wynter-yaxley and contributors).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::desktop::live {

// An app as the Dock knows it: the program behind its windows or shortcut, or its package.
struct AppProcessIdentity {
    std::wstring exe_path;
    std::wstring aumid;
};

// False for an empty identity and for the shared Windows hosts.
bool CanTerminateApp(const AppProcessIdentity& app);
bool IsSharedHostProgram(std::wstring_view exe_path);
// True for a folder many programs share; never an app's own.
bool IsSharedAppFolder(std::wstring_view folder);

// What is known about one process of the session (the pure part, for the unit test).
struct ProcessFacts {
    DWORD pid = 0;
    DWORD parent = 0;
    uint64_t created = 0;   // FILETIME ticks: a parent must be older than its child (PIDs are reused)
    std::wstring path;      // its program
    std::wstring aumid;     // its package's app id, when packaged
    bool has_window = false;  // a visible top-level window of its own
};

// Which processes 强制退出 ends: the app's own (by package, else by program) and, from them down, the children
// started from the app's folders that have no window of their own. `shared_folder` says whether a folder is
// one many programs share (IsSharedAppFolder outside the test).
std::vector<bool> SelectAppProcesses(const std::vector<ProcessFacts>& processes, std::span<const AppProcessIdentity> apps,
                                     const std::function<bool(std::wstring_view folder)>& shared_folder);

// The session's processes 强制退出 would end now.
struct AppTermination {
    size_t app = 0;      // the app's own processes
    size_t helpers = 0;  // background helpers from its folder
};
AppTermination PlanAppTermination(std::span<const AppProcessIdentity> apps);

// Ends them. `failed` counts the ones Windows would not end (an elevated process, from a normal Pulse).
struct AppTerminationResult {
    size_t ended = 0;
    size_t failed = 0;
};
AppTerminationResult TerminateAppProcesses(std::span<const AppProcessIdentity> apps);

} // namespace pulse::desktop::live
