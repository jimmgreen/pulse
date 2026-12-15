// host_single_instance.h - Per-user, per-session single-instance takeover for pulse_desktop_host.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::desktop::host {

inline constexpr uint32_t kActiveInfoMagic = 0x50444849u; // 'PDHI'
inline constexpr uint32_t kActiveInfoVersion = 1u;
inline constexpr wchar_t kTakeoverMessageName[] = L"Pulse.DesktopHost.Takeover.v1";
inline constexpr LRESULT kTakeoverAck = 0x50544B4F; // 'PTKO'

struct ActiveHostInfo {
    uint32_t magic = 0;
    uint32_t version = 0;
    uint32_t pid = 0;
    uint32_t reserved_pad = 0;
    uint64_t hwnd = 0;
    uint64_t creation_time_ft = 0;
    uint32_t generation = 0;
    uint32_t reserved_tail = 0;
};

struct HostLaunchModes {
    bool probe_hierarchy = false;
    bool restore_icons = false;
    bool verify_hosted_edit = false;
    bool benchmark_4k = false;
    bool benchmark_live_memory = false;
    bool render_snapshots = false;
    bool check_lumatext = false;
    bool taskbar_guard = false;
    bool selftest = false;
    bool headless_test_env = false;
};

inline bool IsHeadlessTestMode() noexcept {
    wchar_t val[8]{};
    const DWORD len = GetEnvironmentVariableW(L"PULSE_DESKTOP_HEADLESS_TEST", val, ARRAYSIZE(val));
    return len > 0 && val[0] != L'0';
}

inline bool ShouldEnableSingleInstance(const HostLaunchModes& modes) noexcept {
    return !modes.probe_hierarchy &&
           !modes.restore_icons &&
           !modes.verify_hosted_edit &&
           !modes.benchmark_4k &&
           !modes.benchmark_live_memory &&
           !modes.render_snapshots &&
           !modes.check_lumatext &&
           !modes.taskbar_guard &&
           !modes.selftest &&
           !modes.headless_test_env;
}

inline std::wstring SanitizeInstanceId(std::wstring_view raw) {
    std::wstring out;
    out.reserve(raw.size() < 64u ? raw.size() : 64u);
    for (wchar_t ch : raw) {
        const bool ok = (ch >= L'a' && ch <= L'z') ||
                        (ch >= L'A' && ch <= L'Z') ||
                        (ch >= L'0' && ch <= L'9') ||
                        ch == L'-' || ch == L'_';
        if (ok) {
            out.push_back(ch);
            if (out.size() >= 64u) break;
        }
    }
    return out;
}

namespace detail {

inline std::wstring CurrentUserSidString() {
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

inline DWORD CurrentSessionId() noexcept {
    DWORD session_id = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &session_id);
    return session_id;
}

inline std::wstring BuildSyncObjectName(const wchar_t* kind, std::wstring_view instance_id) {
    const std::wstring sid = CurrentUserSidString();
    if (sid.empty()) return {};
    std::wstring name = L"Local\\Pulse.DesktopHost.";
    name += kind;
    name += L".";
    name += sid;
    name += L".S";
    name += std::to_wstring(CurrentSessionId());
    const std::wstring clean_id = SanitizeInstanceId(instance_id);
    if (!clean_id.empty()) {
        name += L".";
        name += clean_id;
    }
    return name;
}

inline bool IsNamedMutexHeldByOther(const std::wstring& mutex_name) noexcept {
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

} // namespace detail

// Pure Kernel32+Advapi32 probe (zero USER32 imports, safe for pulse_desktop.dll):
// returns true when another live desktop host currently holds Active (or is mid-takeover).
inline bool IsActiveDesktopHostRunning(std::wstring_view instance_id = {}) noexcept {
    try {
        const std::wstring active_name = detail::BuildSyncObjectName(L"Active", instance_id);
        if (detail::IsNamedMutexHeldByOther(active_name)) return true;
        const std::wstring lock_name = detail::BuildSyncObjectName(L"TakeoverLock", instance_id);
        return detail::IsNamedMutexHeldByOther(lock_name);
    } catch (...) {
        return false;
    }
}

// Pure Kernel32+Advapi32 read of the ActiveInfo shared-memory block.
inline bool ReadActiveDesktopHostInfo(ActiveHostInfo& out, std::wstring_view instance_id = {}) noexcept {
    out = {};
    try {
        const std::wstring name = detail::BuildSyncObjectName(L"ActiveInfo", instance_id);
        if (name.empty()) return false;
        HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, name.c_str());
        if (!mapping) return false;
        const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(ActiveHostInfo));
        if (!view) {
            CloseHandle(mapping);
            return false;
        }
        std::memcpy(&out, view, sizeof(ActiveHostInfo));
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        return out.magic == kActiveInfoMagic && out.version == kActiveInfoVersion;
    } catch (...) {
        return false;
    }
}

enum class TakeoverMethod : uint8_t {
    None = 0,
    Graceful = 1,
    WmClose = 2,
    Terminate = 3,
};

const char* TakeoverMethodName(TakeoverMethod method) noexcept;
UINT RegisterHostTakeoverMessage() noexcept;

struct TakeoverPeerReport {
    DWORD pid = 0;
    HWND hwnd = nullptr;
    TakeoverMethod method = TakeoverMethod::None;
    bool exited = false;
    DWORD wait_result = WAIT_FAILED;
};

struct TakeoverReport {
    bool lock_acquired = false;
    bool active_acquired = false;
    uint32_t generation = 0;
    std::vector<TakeoverPeerReport> peers;
};

class HostSingleInstance {
public:
    HostSingleInstance() = default;
    ~HostSingleInstance();
    HostSingleInstance(const HostSingleInstance&) = delete;
    HostSingleInstance& operator=(const HostSingleInstance&) = delete;

    // Acquires TakeoverLock (8000ms), discovers & takes over all peer interactive hosts
    // (graceful kMsgHostTakeover -> WM_CLOSE -> TerminateProcess(0)), acquires Active mutex,
    // and writes ActiveInfo (with hwnd = 0). Keeps TakeoverLock held until
    // PublishHwndAndReleaseTakeoverLock() is called (or destructor runs).
    bool AcquireAndTakeOver(std::wstring_view instance_id = {},
                            TakeoverReport* out_report = nullptr);

    // Publishes own HWND into ActiveInfo and releases TakeoverLock.
    bool PublishHwndAndReleaseTakeoverLock(HWND hwnd) noexcept;

    // Releases TakeoverLock early (e.g. if startup fails before window creation).
    void ReleaseTakeoverLock() noexcept;

    // Releases ActiveInfo & Active mutex before exit (or immediately during takeover handling).
    void ReleaseActive() noexcept;

    bool HasActiveLock() const noexcept { return active_owned_; }
    bool HasTakeoverLock() const noexcept { return takeover_lock_owned_; }
    const std::wstring& InstanceId() const noexcept { return instance_id_; }
    uint32_t Generation() const noexcept { return generation_; }

private:
    std::wstring instance_id_;
    HANDLE takeover_lock_ = nullptr;
    bool takeover_lock_owned_ = false;
    HANDLE active_mutex_ = nullptr;
    bool active_owned_ = false;
    HANDLE active_info_mapping_ = nullptr;
    ActiveHostInfo* active_info_view_ = nullptr;
    uint32_t generation_ = 0;
};

} // namespace pulse::desktop::host
