// system_power.cpp - lock, sleep, sign out, restart and shut down for the Dock's ⏻ panel.
#include "host/live/system_power.h"

namespace pulse::desktop::live {
namespace {

constexpr DWORD kPlannedReason = SHTDN_REASON_MAJOR_OTHER | SHTDN_REASON_MINOR_OTHER | SHTDN_REASON_FLAG_PLANNED;

HMODULE PowrProf() noexcept {
    static HMODULE mod = LoadLibraryExW(L"PowrProf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod;
}

bool ReadDword(HKEY root, const wchar_t* key, const wchar_t* value, DWORD& out) noexcept {
    DWORD size = sizeof(out);
    return RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &out, &size) == ERROR_SUCCESS;
}

// 设置 › 账户 › 登录选项 › 自动保存可重启的应用，并在我重新登录时重启它们.
bool RestartAppsSettingOn() noexcept {
    DWORD v = 0;
    return ReadDword(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon",
                     L"RestartApps", v) && v != 0;
}

// 控制面板 › 电源选项 › 启用快速启动.
bool FastStartupOn() noexcept {
    DWORD v = 0;
    return ReadDword(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Power",
                     L"HiberbootEnabled", v) && v != 0;
}

bool EnableShutdownPrivilege() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid) != FALSE;
    if (ok) {
        // AdjustTokenPrivileges succeeds even when the privilege is not held; ERROR_NOT_ALL_ASSIGNED says so.
        ok = AdjustTokenPrivileges(token, FALSE, &tp, 0, nullptr, nullptr) != FALSE && GetLastError() == ERROR_SUCCESS;
    }
    const DWORD err = GetLastError();
    CloseHandle(token);
    SetLastError(err);
    return ok;
}

bool PowerCapabilities(SYSTEM_POWER_CAPABILITIES& caps) noexcept {
    using Fn = BOOLEAN(WINAPI*)(PSYSTEM_POWER_CAPABILITIES);
    static const auto fn = PowrProf() ? reinterpret_cast<Fn>(GetProcAddress(PowrProf(), "GetPwrCapabilities")) : nullptr;
    caps = {};
    return fn && fn(&caps);
}

bool SuspendToSleep(HWND owner) noexcept {
    SYSTEM_POWER_CAPABILITIES caps{};
    if (!PowerCapabilities(caps)) return false;
    if (caps.SystemS1 || caps.SystemS2 || caps.SystemS3) {
        using Fn = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
        static const auto fn = PowrProf() ? reinterpret_cast<Fn>(GetProcAddress(PowrProf(), "SetSuspendState")) : nullptr;
        if (!fn || !EnableShutdownPrivilege()) return false;
        return fn(FALSE, FALSE, FALSE) != FALSE;
    }
    if (caps.AoAc && owner && IsWindow(owner)) {
        // Modern Standby has no S3 to suspend into: the PC enters standby when the screen goes off.
        return PostMessageW(owner, WM_SYSCOMMAND, SC_MONITORPOWER, 2) != FALSE;
    }
    SetLastError(ERROR_NOT_SUPPORTED);
    return false;
}

bool StartShutdown(SystemPowerAction action) noexcept {
    if (!EnableShutdownPrivilege()) return false;
    const DWORD flags = SystemShutdownFlags(action, RestartAppsSettingOn(), FastStartupOn());
    DWORD err = InitiateShutdownW(nullptr, nullptr, 0, flags, kPlannedReason);
    if (err != ERROR_SUCCESS && (flags & SHUTDOWN_HYBRID)) {
        // Fast startup on with hibernation off: shut down fully instead.
        err = InitiateShutdownW(nullptr, nullptr, 0, flags & ~static_cast<DWORD>(SHUTDOWN_HYBRID), kPlannedReason);
    }
    SetLastError(err);
    return err == ERROR_SUCCESS;
}

}  // namespace

std::string_view SystemPowerActionKey(SystemPowerAction action) noexcept {
    switch (action) {
    case SystemPowerAction::Lock: return "lock";
    case SystemPowerAction::Sleep: return "sleep";
    case SystemPowerAction::SignOut: return "signout";
    case SystemPowerAction::Restart: return "restart";
    case SystemPowerAction::Shutdown: return "shutdown";
    }
    return {};
}

std::optional<SystemPowerAction> ParseSystemPowerAction(std::string_view key) noexcept {
    for (const auto a : {SystemPowerAction::Lock, SystemPowerAction::Sleep, SystemPowerAction::SignOut,
                         SystemPowerAction::Restart, SystemPowerAction::Shutdown}) {
        if (SystemPowerActionKey(a) == key) return a;
    }
    return std::nullopt;
}

DWORD SystemShutdownFlags(SystemPowerAction action, bool restart_apps, bool fast_startup) noexcept {
    switch (action) {
    case SystemPowerAction::Restart: return SHUTDOWN_RESTART | (restart_apps ? SHUTDOWN_RESTARTAPPS : 0u);
    case SystemPowerAction::Shutdown: return SHUTDOWN_POWEROFF | (fast_startup ? SHUTDOWN_HYBRID : 0u);
    default: return 0;
    }
}

bool SystemSleepAvailable() noexcept {
    SYSTEM_POWER_CAPABILITIES caps{};
    return PowerCapabilities(caps) && (caps.SystemS1 || caps.SystemS2 || caps.SystemS3 || caps.AoAc);
}

bool RunSystemPowerAction(SystemPowerAction action, HWND owner) noexcept {
    switch (action) {
    case SystemPowerAction::Lock: return LockWorkStation() != FALSE;
    case SystemPowerAction::Sleep: return SuspendToSleep(owner);
    case SystemPowerAction::SignOut: return ExitWindowsEx(EWX_LOGOFF, kPlannedReason) != FALSE;
    case SystemPowerAction::Restart:
    case SystemPowerAction::Shutdown: return StartShutdown(action);
    }
    return false;
}

}  // namespace pulse::desktop::live
