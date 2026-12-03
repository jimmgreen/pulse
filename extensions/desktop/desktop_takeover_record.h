// desktop_takeover_record.h - Crash-safe ownership of Explorer's native icon view and, while the Dock is on,
// of the Windows taskbar. The host records the exact SysListView32 before hiding it asynchronously. Recovery
// restores only the owned view; legacy records without a HWND still restore the earlier Show desktop icons
// switch. The taskbar has a record of its own (TaskbarHidden / TaskbarPrevState / TaskbarOwnerPid), written
// before the taskbar is touched, so whoever finds it with a dead owner puts the taskbar back.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <sddl.h>
#include <cstdint>
#include <string>
#include <vector>

namespace desktop_takeover {

inline constexpr wchar_t kDefaultRecordKey[] = L"Software\\Pulse\\DesktopTakeover";

inline constexpr UINT kCmdToggleDesktopIcons = 0x7402;

// One desktop surface per Windows session. A second host (a second Pulse running beside the first, or a
// second plugin instance) would mount a second surface over the first: both keep "directly above the
// desktop" every 300 ms and swap places, each host takes the other's surface for a live wallpaper and
// refracts it, and the widgets under liquid glass flicker for as long as both run.
inline constexpr wchar_t kHostSingletonMutexName[] = L"Local\\Pulse.DesktopHost.Surface";
// Exit code of a host that found the desktop already taken by another live host: not a crash, so the
// plugin neither restarts it nor touches the other host's icon takeover.
inline constexpr DWORD kHostExitDesktopOwned = 0x50440001u;

struct TakeoverState {
    bool active = false;
    bool hid_icons = false;  // the host turned "Show desktop icons" off and owes turning it back on
    uint64_t listview_hwnd = 0;
    uint32_t host_pid = 0;
    uint32_t crash_count = 0;
    uint64_t last_crash_tick_ms = 0;
    std::wstring snapshot_path;
};

namespace detail {

inline BOOL CALLBACK FindDefViewEnumProc(HWND top, LPARAM lparam) noexcept {
    auto* out_defview = reinterpret_cast<HWND*>(lparam);
    wchar_t cls[64]{};
    if (GetClassNameW(top, cls, ARRAYSIZE(cls)) <= 0) return TRUE;
    if (wcscmp(cls, L"Progman") != 0 && wcscmp(cls, L"WorkerW") != 0) return TRUE;
    HWND def_view = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view) {
        *out_defview = def_view;
        return FALSE;
    }
    return TRUE;
}

inline bool ProcessAlive(DWORD pid) noexcept {
    if (pid == 0) return false;
    HANDLE proc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return false;
    DWORD exit_code = 0;
    const bool alive = GetExitCodeProcess(proc, &exit_code) && exit_code == STILL_ACTIVE &&
                       WaitForSingleObject(proc, 0) == WAIT_TIMEOUT;
    CloseHandle(proc);
    return alive;
}

inline bool WriteDword(HKEY key, const wchar_t* name, DWORD value) noexcept {
    return RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
}

inline bool WriteQword(HKEY key, const wchar_t* name, uint64_t value) noexcept {
    return RegSetValueExW(key, name, 0, REG_QWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS;
}

inline DWORD ReadDword(HKEY root, const wchar_t* subkey, const wchar_t* name, DWORD fallback = 0) noexcept {
    DWORD value = fallback;
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) {
        return fallback;
    }
    return value;
}

inline uint64_t ReadQword(HKEY root, const wchar_t* subkey, const wchar_t* name, uint64_t fallback = 0) noexcept {
    uint64_t value = fallback;
    DWORD bytes = sizeof(value);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_QWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) {
        return fallback;
    }
    return value;
}

inline std::wstring ReadSz(HKEY root, const wchar_t* subkey, const wchar_t* name) {
    wchar_t buf[2048]{};
    DWORD bytes = sizeof(buf) - sizeof(wchar_t);
    if (RegGetValueW(root, subkey, name, RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS) {
        return {};
    }
    return buf;
}

inline std::wstring CurrentUserSidStringForTakeover() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        return {};
    }
    std::vector<BYTE> buffer(needed);
    const BOOL ok = GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed);
    CloseHandle(token);
    if (!ok) return {};
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR sid_str = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid_str) || !sid_str) return {};
    std::wstring out(sid_str);
    LocalFree(sid_str);
    return out;
}

inline bool IsNamedMutexHeldByOtherForTakeover(const std::wstring& mutex_name) noexcept {
    if (mutex_name.empty()) return false;
    HANDLE h = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, mutex_name.c_str());
    if (!h) return false;
    const DWORD wr = WaitForSingleObject(h, 0);
    if (wr == WAIT_TIMEOUT) {
        CloseHandle(h);
        return true;
    }
    if (wr == WAIT_OBJECT_0 || wr == WAIT_ABANDONED) {
        ReleaseMutex(h);
    }
    CloseHandle(h);
    return false;
}

inline bool IsDefaultActiveHostMutexHeld() noexcept {
    try {
        const std::wstring sid = CurrentUserSidStringForTakeover();
        if (sid.empty()) return false;
        DWORD session_id = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &session_id);
        const std::wstring suffix = sid + L".S" + std::to_wstring(session_id);
        if (IsNamedMutexHeldByOtherForTakeover(L"Local\\Pulse.DesktopHost.Active." + suffix)) return true;
        return IsNamedMutexHeldByOtherForTakeover(L"Local\\Pulse.DesktopHost.TakeoverLock." + suffix);
    } catch (...) {
        return false;
    }
}

} // namespace detail

// Locates Explorer's native desktop SysListView32 across Win10, Win11 21H2-23H2
// (WorkerW parent) and Win11 24H2+ (Progman parent with child WorkerW sibling).
inline HWND FindNativeDesktopDefView() noexcept {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman) {
        if (HWND dv = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr)) {
            return dv;
        }
    }
    HWND def_view = nullptr;
    EnumWindows(&detail::FindDefViewEnumProc, reinterpret_cast<LPARAM>(&def_view));
    return def_view;
}

inline HWND FindNativeDesktopListView() noexcept {
    HWND def_view = FindNativeDesktopDefView();
    if (!def_view) return nullptr;
    return FindWindowExW(def_view, nullptr, L"SysListView32", nullptr);
}

inline TakeoverState ReadState(const wchar_t* reg_key = kDefaultRecordKey) {
    TakeoverState st;
    st.active = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"Active", 0) != 0;
    st.hid_icons = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"HidIcons", 0) != 0;
    st.listview_hwnd = detail::ReadQword(HKEY_CURRENT_USER, reg_key, L"ListViewHwnd", 0);
    st.host_pid = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"HostPid", 0);
    st.crash_count = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"CrashCount", 0);
    st.last_crash_tick_ms = detail::ReadQword(HKEY_CURRENT_USER, reg_key, L"LastCrashTickMs", 0);
    st.snapshot_path = detail::ReadSz(HKEY_CURRENT_USER, reg_key, L"SnapshotPath");
    return st;
}

inline bool RecordActive(DWORD host_pid, bool hid_icons, const std::wstring& snapshot_path,
                         const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, reg_key, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const bool ok =
        detail::WriteDword(key, L"Active", 1u) &&
        detail::WriteDword(key, L"HidIcons", hid_icons ? 1u : 0u) &&
        detail::WriteQword(key, L"ListViewHwnd", 0u) &&
        detail::WriteDword(key, L"HostPid", host_pid) &&
        RegSetValueExW(key, L"SnapshotPath", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(snapshot_path.c_str()),
                       static_cast<DWORD>((snapshot_path.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

// Records Active=1 and HostPid while preserving any existing HidIcons / ListViewHwnd recovery debt
// (e.g., when SysListView32 was already hidden by a prior host during seamless single-instance handoff).
inline bool RecordActivePreservingDebt(DWORD host_pid, const std::wstring& snapshot_path,
                                       const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    const TakeoverState prev = ReadState(reg_key);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, reg_key, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const bool ok =
        detail::WriteDword(key, L"Active", 1u) &&
        detail::WriteDword(key, L"HidIcons", prev.hid_icons ? 1u : 0u) &&
        detail::WriteQword(key, L"ListViewHwnd", prev.listview_hwnd) &&
        detail::WriteDword(key, L"HostPid", host_pid) &&
        RegSetValueExW(key, L"SnapshotPath", 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(snapshot_path.c_str()),
                       static_cast<DWORD>((snapshot_path.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(key);
    return ok;
}

inline bool IsOwnedByProcess(const TakeoverState& st, DWORD pid,
                             bool allow_zero_pid_if_active = false) noexcept {
    if (st.host_pid == pid && pid != 0) return true;
    return allow_zero_pid_if_active && st.host_pid == 0 && st.active;
}

inline void RecordIconsRestored(const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_key, 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
        detail::WriteDword(key, L"HidIcons", 0u);
        RegCloseKey(key);
    }
}

inline bool RecordCrashEvent(uint64_t now_tick_ms, uint64_t window_ms, uint32_t max_crashes,
                             bool& out_tripped_breaker, const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    out_tripped_breaker = false;
    TakeoverState st = ReadState(reg_key);
    uint32_t count = 1u;
    if (st.last_crash_tick_ms != 0 && now_tick_ms >= st.last_crash_tick_ms &&
        (now_tick_ms - st.last_crash_tick_ms) <= window_ms) {
        count = st.crash_count + 1u;
    }
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, reg_key, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    detail::WriteDword(key, L"CrashCount", count);
    detail::WriteQword(key, L"LastCrashTickMs", now_tick_ms);
    if (count >= max_crashes) {
        out_tripped_breaker = true;
        detail::WriteDword(key, L"Active", 0u);
    }
    RegCloseKey(key);
    return true;
}

inline void ClearActive(const wchar_t* reg_key = kDefaultRecordKey, bool remove_key = false) noexcept {
    if (remove_key) {
        RegDeleteTreeW(HKEY_CURRENT_USER, reg_key);
        return;
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_key, 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
        detail::WriteDword(key, L"Active", 0u);
        detail::WriteDword(key, L"HidIcons", 0u);
        detail::WriteDword(key, L"HostPid", 0u);
        detail::WriteDword(key, L"CrashCount", 0u);
        RegCloseKey(key);
    }
}

inline bool ClearActiveIfOwned(DWORD owner_pid,
                               const wchar_t* reg_key = kDefaultRecordKey,
                               bool allow_zero_pid_if_active = false,
                               bool remove_key = false) noexcept {
    const TakeoverState st = ReadState(reg_key);
    if (!IsOwnedByProcess(st, owner_pid, allow_zero_pid_if_active)) return false;
    ClearActive(reg_key, remove_key);
    return true;
}

// Explorer's "Show desktop icons" state, as SHGetSetSettings reports it (HideIcons).
inline bool DesktopIconsHidden() noexcept {
    using GetSetFn = void(WINAPI*)(void*, DWORD, BOOL);
    HMODULE shell = GetModuleHandleW(L"shell32.dll");
    if (!shell) shell = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto get_set = shell ? reinterpret_cast<GetSetFn>(GetProcAddress(shell, "SHGetSetSettings")) : nullptr;
    if (!get_set) return false;
    // SHELLSTATE begins with its flag bit-field; fHideIcons is bit 12. SSF_HIDEICONS = 0x4000.
    DWORD shell_state[16]{};
    get_set(shell_state, 0x00004000u, FALSE);
    return (shell_state[0] & (1u << 12)) != 0;
}

// Flips Explorer's "Show desktop icons" switch through the desktop view, exactly as its menu does.
inline bool ToggleDesktopIcons() noexcept {
    HWND def_view = FindNativeDesktopDefView();
    if (!def_view) return false;
    DWORD_PTR result = 0;
    return SendMessageTimeoutW(def_view, WM_COMMAND, kCmdToggleDesktopIcons, 0, SMTO_ABORTIFHUNG, 3000, &result) != 0;
}

// Hide the actual view without querying Shell's per-process settings cache or changing user preferences.
inline bool HideNativeDesktopListView(HWND list_view, const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    if (!list_view || !IsWindow(list_view)) return false;
    if ((GetWindowLongPtrW(list_view, GWL_STYLE) & WS_VISIBLE) == 0) return false;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_key, 0, KEY_WRITE, &key) != ERROR_SUCCESS) return false;
    const bool recorded = detail::WriteDword(key, L"HidIcons", 1u) &&
        detail::WriteQword(key, L"ListViewHwnd", reinterpret_cast<uintptr_t>(list_view));
    RegCloseKey(key);
    if (!recorded) return false;
    return ShowWindowAsync(list_view, SW_HIDE) != FALSE;
}

inline bool RestoreOwnedListView(HWND list_view, const TakeoverState& state) noexcept {
    if (!state.hid_icons || !list_view || state.listview_hwnd != reinterpret_cast<uintptr_t>(list_view) ||
        !IsWindow(list_view) || (GetWindowLongPtrW(list_view, GWL_STYLE) & WS_VISIBLE) != 0) return false;
    return ShowWindowAsync(list_view, SW_SHOWNOACTIVATE) != FALSE;
}

// Turns the desktop icons back on when this record says the host turned them off.
inline bool RestoreDesktopIcons(const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    const TakeoverState st = ReadState(reg_key);
    bool restored = false;
    if (st.hid_icons && st.listview_hwnd == 0 && DesktopIconsHidden()) restored = ToggleDesktopIcons();
    if (RestoreOwnedListView(FindNativeDesktopListView(), st)) restored = true;
    RecordIconsRestored(reg_key);
    return restored;
}

// ---------------------------------------------------------------------------------------------------------
// The Windows taskbar, hidden while the Dock is on. Auto-hide alone still slides the taskbar in when the
// pointer touches the screen edge, so the host also hides the taskbar windows themselves. Neither survives
// the host on its own terms: the record below says what to give back, and every path that can outlive the
// host (its --taskbar-guard process, the plugin's crash handling, Pulse startup) gives it back.
// ---------------------------------------------------------------------------------------------------------

struct TaskbarRecord {
    bool hidden = false;      // the taskbar windows are hidden for the Dock and owed back
    uint32_t prev_state = 0;  // ABM_GETSTATE before the Dock took the taskbar (ABS_AUTOHIDE | ABS_ALWAYSONTOP)
    uint32_t owner_pid = 0;   // the host that hid it
};

inline TaskbarRecord ReadTaskbarRecord(const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    TaskbarRecord r;
    r.hidden = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"TaskbarHidden", 0) != 0;
    r.prev_state = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"TaskbarPrevState", 0);
    r.owner_pid = detail::ReadDword(HKEY_CURRENT_USER, reg_key, L"TaskbarOwnerPid", 0);
    return r;
}

// The taskbar is still hidden for a Dock nobody draws any more.
inline bool TaskbarRecordOrphaned(const TaskbarRecord& r) noexcept {
    return r.hidden && !detail::ProcessAlive(r.owner_pid);
}

// What a host's guard decides once that host is gone: the taskbar is still that host's to give back
// (a host restarted meanwhile has already written its own pid and keeps the taskbar).
inline bool TaskbarGuardShouldRestore(const TaskbarRecord& r, DWORD host_pid) noexcept {
    return r.hidden && host_pid != 0 && r.owner_pid == host_pid;
}

// Writes the ownership record before anything is hidden. A record a dead owner left behind keeps the user's
// original state, not the auto-hide that owner had switched on.
inline bool RecordTaskbarOwnership(DWORD owner_pid, uint32_t current_state,
                                   const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    const TaskbarRecord rec = ReadTaskbarRecord(reg_key);
    const uint32_t prev = rec.hidden ? rec.prev_state : current_state;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, reg_key, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const bool ok = detail::WriteDword(key, L"TaskbarPrevState", prev) &&
                    detail::WriteDword(key, L"TaskbarOwnerPid", owner_pid) &&
                    detail::WriteDword(key, L"TaskbarHidden", 1u);
    RegCloseKey(key);
    return ok;
}

inline void ClearTaskbarRecord(const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, reg_key, 0, KEY_WRITE, &key) == ERROR_SUCCESS) {
        detail::WriteDword(key, L"TaskbarHidden", 0u);
        detail::WriteDword(key, L"TaskbarOwnerPid", 0u);
        RegCloseKey(key);
    }
}

inline bool IsTaskbarWindowClass(const wchar_t* cls) noexcept {
    return cls && (wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0);
}

inline bool IsTaskbarWindow(HWND hwnd) noexcept {
    wchar_t cls[64]{};
    return hwnd && GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) > 0 && IsTaskbarWindowClass(cls);
}

namespace detail {

struct TaskbarWindows {
    HWND items[16]{};
    int count = 0;
};

inline BOOL CALLBACK CollectTaskbarWindowsProc(HWND top, LPARAM lparam) noexcept {
    auto* out = reinterpret_cast<TaskbarWindows*>(lparam);
    if (out->count < static_cast<int>(ARRAYSIZE(out->items)) && IsTaskbarWindow(top)) out->items[out->count++] = top;
    return TRUE;
}

// The primary taskbar and one secondary taskbar per extra monitor.
inline TaskbarWindows CollectTaskbarWindows() noexcept {
    TaskbarWindows w;
    EnumWindows(&CollectTaskbarWindowsProc, reinterpret_cast<LPARAM>(&w));
    return w;
}

// shell32 is resolved at run time, as for SHGetSetSettings above: includers keep their import tables.
inline UINT_PTR AppBarMessage(DWORD msg, APPBARDATA& abd) noexcept {
    using AppBarFn = UINT_PTR(WINAPI*)(DWORD, PAPPBARDATA);
    HMODULE shell = GetModuleHandleW(L"shell32.dll");
    if (!shell) shell = LoadLibraryExW(L"shell32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    auto fn = shell ? reinterpret_cast<AppBarFn>(GetProcAddress(shell, "SHAppBarMessage")) : nullptr;
    return fn ? fn(msg, &abd) : 0;
}

} // namespace detail

// ABM_GETSTATE: ABS_AUTOHIDE when the user lets the taskbar auto-hide.
inline uint32_t QueryTaskbarState() noexcept {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    return static_cast<uint32_t>(detail::AppBarMessage(ABM_GETSTATE, abd));
}

// ABM_SETSTATE applies to every taskbar and is what the taskbar settings page itself sends.
inline void SetTaskbarState(uint32_t state) noexcept {
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    abd.lParam = static_cast<LPARAM>(state);
    detail::AppBarMessage(ABM_SETSTATE, abd);
}

// Hides every taskbar window still showing. Async, so a busy Explorer never stalls the caller.
inline int HideTaskbarWindows() noexcept {
    const detail::TaskbarWindows w = detail::CollectTaskbarWindows();
    int hidden = 0;
    for (int i = 0; i < w.count; ++i) {
        if (IsWindowVisible(w.items[i]) && ShowWindowAsync(w.items[i], SW_HIDE)) ++hidden;
    }
    return hidden;
}

inline void ShowTaskbarWindows() noexcept {
    const detail::TaskbarWindows w = detail::CollectTaskbarWindows();
    for (int i = 0; i < w.count; ++i) {
        if (!IsWindowVisible(w.items[i])) ShowWindowAsync(w.items[i], SW_SHOWNA);
    }
}

// Takes the taskbar for the Dock: auto-hide, so maximized windows get the whole monitor, and hidden, so the
// screen edge reveals nothing. The record is written first: a host dying anywhere after it is recoverable.
inline bool HideTaskbarForDock(DWORD owner_pid, const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) return false;  // Explorer not up yet: try again later
    const uint32_t current = QueryTaskbarState();
    if (!RecordTaskbarOwnership(owner_pid, current, reg_key)) return false;
    if ((current & ABS_AUTOHIDE) == 0) SetTaskbarState(current | ABS_AUTOHIDE);
    HideTaskbarWindows();
    return true;
}

// Gives the taskbar back: shown, with the auto-hide setting it had before the Dock. Without a taskbar to give
// back (Explorer not running) the record stays, so the next recovery still owes it.
inline bool RestoreTaskbar(const wchar_t* reg_key = kDefaultRecordKey) noexcept {
    const TaskbarRecord rec = ReadTaskbarRecord(reg_key);
    if (!rec.hidden) return false;
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) return false;
    if ((rec.prev_state & ABS_AUTOHIDE) == 0 && (QueryTaskbarState() & ABS_AUTOHIDE) != 0) {
        SetTaskbarState(rec.prev_state);
    }
    ShowTaskbarWindows();
    ClearTaskbarRecord(reg_key);
    return true;
}

// Called by Pulse startup / extension disable / crash circuit-breaker:
// If Active == 1 and either extension_enabled is false OR HostPid is dead, turns Explorer's
// desktop icons back on (when the host turned them off) and marks Active = 0.
// A taskbar hidden for the Dock comes back whenever its owner is dead, Active or not (the circuit breaker
// clears Active on its own).
inline bool RecoverOrphanedTakeover(bool extension_enabled,
                                    const wchar_t* reg_key = kDefaultRecordKey,
                                    bool allow_live_desktop = true) noexcept {
    if (allow_live_desktop && reg_key && wcscmp(reg_key, kDefaultRecordKey) == 0 &&
        detail::IsDefaultActiveHostMutexHeld()) {
        return false;
    }
    if (allow_live_desktop && TaskbarRecordOrphaned(ReadTaskbarRecord(reg_key))) RestoreTaskbar(reg_key);
    const TakeoverState st = ReadState(reg_key);
    if (!st.active) return false;
    if (extension_enabled && detail::ProcessAlive(st.host_pid)) return false;
    if (allow_live_desktop) RestoreDesktopIcons(reg_key);
    ClearActive(reg_key, false);
    return true;
}

} // namespace desktop_takeover
