// host_single_instance.cpp - Per-user, per-session single-instance takeover for pulse_desktop_host.
#include "host/host_single_instance.h"
#include "desktop_takeover_record.h"
#include "host/desktop_mount.h"
#include "ipc/desktop_ipc.h"

#include <algorithm>
#include <cwctype>
#include <vector>

namespace pulse::desktop::host {
namespace {

constexpr wchar_t kSurfaceWindowClass[] = L"PulseDesktopSurfaceWindow";
constexpr DWORD kTakeoverLockTimeoutMs = 8000;
constexpr DWORD kActiveMutexTimeoutMs = 2000;
constexpr UINT kTakeoverSendTimeoutMs = 800;
constexpr DWORD kTakeoverGracefulWaitMs = 3000;
constexpr DWORD kTakeoverTerminateWaitMs = 1500;

struct ScopedSecurityAttributes {
    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;

    bool InitializeForSid(const std::wstring& sid) noexcept {
        Reset();
        if (sid.empty()) return false;
        const std::wstring sddl = L"D:P(A;;GA;;;" + sid + L")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &sd, nullptr) || !sd) {
            sd = nullptr;
            return false;
        }
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
        return true;
    }

    void Reset() noexcept {
        if (sd) {
            LocalFree(sd);
            sd = nullptr;
        }
        sa = {};
    }

    ~ScopedSecurityAttributes() { Reset(); }
    ScopedSecurityAttributes() = default;
    ScopedSecurityAttributes(const ScopedSecurityAttributes&) = delete;
    ScopedSecurityAttributes& operator=(const ScopedSecurityAttributes&) = delete;
};

struct ScopedHandle {
    HANDLE handle = nullptr;
    explicit ScopedHandle(HANDLE h = nullptr) noexcept : handle(h) {}
    ~ScopedHandle() {
        if (handle && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
};

std::wstring ToLowerAsciiWide(std::wstring_view in) {
    std::wstring out(in);
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

std::wstring ProcessTokenSidString(HANDLE proc) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(proc, TOKEN_QUERY, &token)) return {};
    ScopedHandle token_guard(token);
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) return {};
    std::vector<BYTE> buffer(needed);
    if (!GetTokenInformation(token, TokenUser, buffer.data(), needed, &needed)) return {};
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR sid_str = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid_str) || !sid_str) return {};
    std::wstring out(sid_str);
    LocalFree(sid_str);
    return out;
}

bool QueryProcessCreationTimeFt(HANDLE proc, uint64_t& out_ft) noexcept {
    FILETIME create_ft{}, exit_ft{}, kernel_ft{}, user_ft{};
    if (!GetProcessTimes(proc, &create_ft, &exit_ft, &kernel_ft, &user_ft)) {
        out_ft = 0;
        return false;
    }
    out_ft = (static_cast<uint64_t>(create_ft.dwHighDateTime) << 32) |
             static_cast<uint64_t>(create_ft.dwLowDateTime);
    return true;
}

std::wstring QueryProcessImageBasenameLower(HANDLE proc) {
    wchar_t path[MAX_PATH * 4]{};
    DWORD len = ARRAYSIZE(path);
    if (!QueryFullProcessImageNameW(proc, 0, path, &len) || len == 0) return {};
    std::wstring_view view(path, len);
    const size_t slash = view.find_last_of(L"\\/");
    if (slash != std::wstring_view::npos) {
        view.remove_prefix(slash + 1);
    }
    return ToLowerAsciiWide(view);
}

// Checks whether a same-user process's command line contains a non-interactive/exempt flag
// (e.g. --taskbar-guard, --probe-hierarchy, --restore-icons, --selftest, --instance-id).
bool IsProcessCommandLineNonInteractive(HANDLE proc) noexcept {
    using NtQueryInfoProcFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
    static const auto nt_query = []() noexcept -> NtQueryInfoProcFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<NtQueryInfoProcFn>(GetProcAddress(ntdll, "NtQueryInformationProcess")) : nullptr;
    }();
    if (!nt_query) return false;

    constexpr ULONG kProcessCommandLineInformation = 60u;
    ULONG needed = 0;
    (void)nt_query(proc, kProcessCommandLineInformation, nullptr, 0, &needed);
    if (needed < sizeof(void*) * 2 || needed > 65536u) return false;

    std::vector<BYTE> buf(needed + 64u, 0);
    ULONG ret_len = 0;
    const LONG status = nt_query(proc, kProcessCommandLineInformation, buf.data(),
                                 static_cast<ULONG>(buf.size()), &ret_len);
    if (status < 0) return false;

    struct LocalUnicodeString {
        USHORT Length;
        USHORT MaximumLength;
        PWSTR Buffer;
    };
    const auto* us = reinterpret_cast<const LocalUnicodeString*>(buf.data());
    if (!us->Buffer || us->Length == 0) return false;

    const std::wstring cmd = ToLowerAsciiWide(std::wstring_view(us->Buffer, us->Length / sizeof(wchar_t)));
    static constexpr const wchar_t* kExemptTokens[] = {
        L"--taskbar-guard",
        L"--probe-hierarchy",
        L"--restore-icons",
        L"--verify-hosted-edit",
        L"--benchmark-4k",
        L"--benchmark-live-memory",
        L"--render-snapshots",
        L"--check-lumatext",
        L"--selftest",
        L"--instance-id",
    };
    for (const wchar_t* tok : kExemptTokens) {
        if (cmd.find(tok) != std::wstring::npos) return true;
    }
    return false;
}

struct PeerCandidate {
    DWORD pid = 0;
    HWND hwnd = nullptr;
    uint64_t expected_creation_ft = 0;
    bool has_expected_creation = false;
    const char* source = "";
};

struct EnumSurfaceCtx {
    DWORD self_pid = 0;
    std::vector<PeerCandidate>* peers = nullptr;
};

BOOL CALLBACK EnumSurfaceWindowProc(HWND hwnd, LPARAM lparam) noexcept {
    auto* ctx = reinterpret_cast<EnumSurfaceCtx*>(lparam);
    if (!ctx || !ctx->peers) return FALSE;
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) <= 0) return TRUE;
    if (wcscmp(cls, kSurfaceWindowClass) != 0) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->self_pid) return TRUE;

    for (auto& existing : *ctx->peers) {
        if (existing.pid == pid) {
            if (!existing.hwnd || !IsWindow(existing.hwnd)) {
                existing.hwnd = hwnd;
            }
            return TRUE;
        }
    }
    PeerCandidate cand{};
    cand.pid = pid;
    cand.hwnd = hwnd;
    cand.source = "enum_windows";
    ctx->peers->push_back(cand);
    return TRUE;
}

} // namespace

const char* TakeoverMethodName(TakeoverMethod method) noexcept {
    switch (method) {
    case TakeoverMethod::None: return "none";
    case TakeoverMethod::Graceful: return "graceful";
    case TakeoverMethod::WmClose: return "wm_close";
    case TakeoverMethod::Terminate: return "terminate";
    default: return "unknown";
    }
}

UINT RegisterHostTakeoverMessage() noexcept {
    static const UINT msg = RegisterWindowMessageW(kTakeoverMessageName);
    return msg;
}

HostSingleInstance::~HostSingleInstance() {
    ReleaseActive();
    ReleaseTakeoverLock();
}

bool HostSingleInstance::AcquireAndTakeOver(std::wstring_view instance_id, TakeoverReport* out_report) {
    ReleaseActive();
    ReleaseTakeoverLock();

    if (out_report) *out_report = {};
    instance_id_ = SanitizeInstanceId(instance_id);

    const DWORD self_pid = GetCurrentProcessId();
    const DWORD my_session = detail::CurrentSessionId();
    const std::wstring my_sid = detail::CurrentUserSidString();
    if (my_sid.empty()) {
        mount::MountLog("single_instance abort: empty current user SID");
        return false;
    }

    ScopedSecurityAttributes sec;
    if (!sec.InitializeForSid(my_sid)) {
        mount::MountLog("single_instance abort: failed to build user SID DACL err=%lu", GetLastError());
        return false;
    }

    const std::wstring lock_name = detail::BuildSyncObjectName(L"TakeoverLock", instance_id_);
    const std::wstring active_name = detail::BuildSyncObjectName(L"Active", instance_id_);
    const std::wstring info_name = detail::BuildSyncObjectName(L"ActiveInfo", instance_id_);

    // Step 1: Acquire TakeoverLock (serialized across startups; tolerate WAIT_ABANDONED).
    takeover_lock_ = CreateMutexW(&sec.sa, FALSE, lock_name.c_str());
    if (!takeover_lock_) {
        mount::MountLog("single_instance abort: CreateMutex(TakeoverLock) failed err=%lu", GetLastError());
        return false;
    }
    const DWORD lock_wait = WaitForSingleObject(takeover_lock_, kTakeoverLockTimeoutMs);
    if (lock_wait != WAIT_OBJECT_0 && lock_wait != WAIT_ABANDONED) {
        mount::MountLog("single_instance abort: Wait(TakeoverLock) failed wait=%lu err=%lu", lock_wait, GetLastError());
        CloseHandle(takeover_lock_);
        takeover_lock_ = nullptr;
        return false;
    }
    takeover_lock_owned_ = true;
    if (out_report) out_report->lock_acquired = true;

    // Open or create ActiveInfo mapping while holding TakeoverLock so we can inspect any prior host.
    active_info_mapping_ = CreateFileMappingW(
        INVALID_HANDLE_VALUE, &sec.sa, PAGE_READWRITE, 0, sizeof(ActiveHostInfo), info_name.c_str());
    if (!active_info_mapping_) {
        mount::MountLog("single_instance abort: CreateFileMapping(ActiveInfo) failed err=%lu", GetLastError());
        ReleaseTakeoverLock();
        return false;
    }
    active_info_view_ = static_cast<ActiveHostInfo*>(
        MapViewOfFile(active_info_mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ActiveHostInfo)));
    if (!active_info_view_) {
        mount::MountLog("single_instance abort: MapViewOfFile(ActiveInfo) failed err=%lu", GetLastError());
        ReleaseActive();
        ReleaseTakeoverLock();
        return false;
    }

    // Step 2: Discover all peer interactive hosts (pid != self).
    std::vector<PeerCandidate> peers;
    uint32_t prev_generation = 0;
    {
        ActiveHostInfo existing{};
        std::memcpy(&existing, active_info_view_, sizeof(ActiveHostInfo));
        if (existing.magic == kActiveInfoMagic && existing.version == kActiveInfoVersion) {
            prev_generation = existing.generation;
            if (existing.pid != 0 && existing.pid != self_pid) {
                PeerCandidate cand{};
                cand.pid = existing.pid;
                cand.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(existing.hwnd));
                cand.expected_creation_ft = existing.creation_time_ft;
                cand.has_expected_creation = (existing.creation_time_ft != 0);
                cand.source = "active_info";
                peers.push_back(cand);
            }
        }
    }

    // Default interactive mode also fallback-discovers legacy / pre-single-instance hosts via
    // EnumWindows(PulseDesktopSurfaceWindow) and DesktopTakeover\HostPid.
    // Isolated --instance-id mode NEVER scans default hosts.
    if (instance_id_.empty()) {
        EnumSurfaceCtx enum_ctx{self_pid, &peers};
        EnumWindows(&EnumSurfaceWindowProc, reinterpret_cast<LPARAM>(&enum_ctx));

        const desktop_takeover::TakeoverState st = desktop_takeover::ReadState();
        if (st.host_pid != 0 && st.host_pid != self_pid) {
            const bool already_listed = std::any_of(peers.begin(), peers.end(), [&](const PeerCandidate& p) {
                return p.pid == st.host_pid;
            });
            if (!already_listed) {
                PeerCandidate cand{};
                cand.pid = st.host_pid;
                cand.hwnd = nullptr;
                cand.source = "takeover_reg";
                peers.push_back(cand);
            }
        }
    }

    // Step 3: Graceful takeover first + bounded fallback (ALWAYS exit code 0).
    const std::wstring self_basename = QueryProcessImageBasenameLower(GetCurrentProcess());
    const UINT takeover_msg = RegisterHostTakeoverMessage();

    for (auto& peer : peers) {
        DWORD peer_session = 0;
        if (!ProcessIdToSessionId(peer.pid, &peer_session) || peer_session != my_session) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=session_mismatch(%lu!=%lu)",
                            static_cast<unsigned long>(peer.pid), peer.source,
                            static_cast<unsigned long>(peer_session), static_cast<unsigned long>(my_session));
            continue;
        }

        ScopedHandle proc(OpenProcess(
            SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, peer.pid));
        if (!proc.handle) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=open_failed err=%lu",
                            static_cast<unsigned long>(peer.pid), peer.source, GetLastError());
            continue;
        }
        if (WaitForSingleObject(proc.handle, 0) == WAIT_OBJECT_0) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=already_exited",
                            static_cast<unsigned long>(peer.pid), peer.source);
            continue;
        }

        if (peer.has_expected_creation) {
            uint64_t actual_ct = 0;
            if (!QueryProcessCreationTimeFt(proc.handle, actual_ct) || actual_ct != peer.expected_creation_ft) {
                mount::MountLog("single_instance skip peer=%lu source=%s reason=pid_reused",
                                static_cast<unsigned long>(peer.pid), peer.source);
                continue;
            }
        }

        const std::wstring peer_sid = ProcessTokenSidString(proc.handle);
        if (peer_sid.empty() || _wcsicmp(peer_sid.c_str(), my_sid.c_str()) != 0) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=sid_mismatch",
                            static_cast<unsigned long>(peer.pid), peer.source);
            continue;
        }

        const std::wstring peer_basename = QueryProcessImageBasenameLower(proc.handle);
        const bool basename_ok = instance_id_.empty()
            ? (peer_basename == L"pulse_desktop_host.exe")
            : (peer_basename == L"pulse_desktop_host.exe" ||
               (!self_basename.empty() && peer_basename == self_basename));
        if (!basename_ok) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=image_mismatch(%s)",
                            static_cast<unsigned long>(peer.pid), peer.source,
                            ipc::WideToUtf8(peer_basename).c_str());
            continue;
        }

        if (instance_id_.empty() && IsProcessCommandLineNonInteractive(proc.handle)) {
            mount::MountLog("single_instance skip peer=%lu source=%s reason=non_interactive_helper",
                            static_cast<unsigned long>(peer.pid), peer.source);
            continue;
        }

        HWND valid_hwnd = nullptr;
        if (peer.hwnd && IsWindow(peer.hwnd)) {
            DWORD wnd_pid = 0;
            GetWindowThreadProcessId(peer.hwnd, &wnd_pid);
            if (wnd_pid == peer.pid) {
                valid_hwnd = peer.hwnd;
            }
        }

        TakeoverPeerReport rep{};
        rep.pid = peer.pid;
        rep.hwnd = valid_hwnd;

        if (valid_hwnd) {
            DWORD_PTR reply = 0;
            const LRESULT smt = SendMessageTimeoutW(
                valid_hwnd,
                takeover_msg,
                static_cast<WPARAM>(self_pid),
                static_cast<LPARAM>(1), // skip_restore = 1
                SMTO_ABORTIFHUNG | SMTO_NORMAL,
                kTakeoverSendTimeoutMs,
                &reply);
            if (smt != 0 && static_cast<LRESULT>(reply) == kTakeoverAck) {
                rep.method = TakeoverMethod::Graceful;
            } else {
                PostMessageW(valid_hwnd, WM_CLOSE, 0, 0);
                rep.method = TakeoverMethod::WmClose;
            }
        }

        DWORD wr = WaitForSingleObject(proc.handle, kTakeoverGracefulWaitMs);
        if (wr != WAIT_OBJECT_0) {
            // Bounded fallback: ALWAYS terminate with exit code 0 so parent pulse.exe never
            // misclassifies single-instance takeover as a host crash!
            TerminateProcess(proc.handle, 0);
            rep.method = TakeoverMethod::Terminate;
            wr = WaitForSingleObject(proc.handle, kTakeoverTerminateWaitMs);
        }
        rep.wait_result = wr;
        rep.exited = (wr == WAIT_OBJECT_0);
        mount::MountLog("single_instance takeover peer=%lu source=%s hwnd=%p method=%s wait=%lu exited=%d",
                        static_cast<unsigned long>(rep.pid), peer.source, rep.hwnd,
                        TakeoverMethodName(rep.method), static_cast<unsigned long>(rep.wait_result),
                        rep.exited ? 1 : 0);
        if (out_report) out_report->peers.push_back(rep);
    }

    // Step 4a: Acquire Active mutex and publish own ActiveInfo (hwnd=0 until window is mounted).
    active_mutex_ = CreateMutexW(&sec.sa, FALSE, active_name.c_str());
    if (!active_mutex_) {
        mount::MountLog("single_instance abort: CreateMutex(Active) failed err=%lu", GetLastError());
        ReleaseActive();
        ReleaseTakeoverLock();
        return false;
    }
    const DWORD active_wait = WaitForSingleObject(active_mutex_, kActiveMutexTimeoutMs);
    if (active_wait != WAIT_OBJECT_0 && active_wait != WAIT_ABANDONED) {
        mount::MountLog("single_instance abort: Wait(Active) failed wait=%lu err=%lu", active_wait, GetLastError());
        CloseHandle(active_mutex_);
        active_mutex_ = nullptr;
        ReleaseActive();
        ReleaseTakeoverLock();
        return false;
    }
    active_owned_ = true;

    uint64_t self_creation_ft = 0;
    QueryProcessCreationTimeFt(GetCurrentProcess(), self_creation_ft);
    generation_ = prev_generation + 1u;

    ActiveHostInfo info{};
    info.magic = kActiveInfoMagic;
    info.version = kActiveInfoVersion;
    info.pid = self_pid;
    info.hwnd = 0;
    info.creation_time_ft = self_creation_ft;
    info.generation = generation_;
    std::memcpy(active_info_view_, &info, sizeof(ActiveHostInfo));

    if (out_report) {
        out_report->active_acquired = true;
        out_report->generation = generation_;
    }

    mount::MountLog("single_instance active acquired gen=%u peers=%zu instance=%s",
                    generation_, peers.size(),
                    instance_id_.empty() ? "default" : ipc::WideToUtf8(instance_id_).c_str());
    return true;
}

bool HostSingleInstance::PublishHwndAndReleaseTakeoverLock(HWND hwnd) noexcept {
    if (!active_owned_ || !active_info_view_) {
        ReleaseTakeoverLock();
        return false;
    }
    const uint64_t raw_hwnd = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&active_info_view_->hwnd),
                          static_cast<LONG64>(raw_hwnd));
    mount::MountLog("single_instance published hwnd=%p gen=%u", hwnd, generation_);
    ReleaseTakeoverLock();
    return true;
}

void HostSingleInstance::ReleaseTakeoverLock() noexcept {
    if (takeover_lock_) {
        if (takeover_lock_owned_) {
            ReleaseMutex(takeover_lock_);
            takeover_lock_owned_ = false;
        }
        CloseHandle(takeover_lock_);
        takeover_lock_ = nullptr;
    }
}

void HostSingleInstance::ReleaseActive() noexcept {
    if (active_info_view_) {
        if (active_owned_ && active_info_view_->pid == GetCurrentProcessId()) {
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&active_info_view_->hwnd), 0);
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&active_info_view_->pid), 0);
        }
        UnmapViewOfFile(active_info_view_);
        active_info_view_ = nullptr;
    }
    if (active_info_mapping_) {
        CloseHandle(active_info_mapping_);
        active_info_mapping_ = nullptr;
    }
    if (active_mutex_) {
        if (active_owned_) {
            ReleaseMutex(active_mutex_);
            active_owned_ = false;
        }
        CloseHandle(active_mutex_);
        active_mutex_ = nullptr;
    }
}

} // namespace pulse::desktop::host
