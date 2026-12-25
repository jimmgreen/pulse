#include "process_startup.h"

#include <winternl.h>

namespace pulse::dialog_broker {
namespace {

// KTHREAD_STATE and KWAIT_REASON values as reported by SYSTEM_THREAD_INFORMATION in
// SystemProcessInformation. They are documented kernel enum ordinals (ntkeapi.h), not public
// SDK constants, so they are named here.
constexpr ULONG kThreadStateWaiting = 5;
constexpr ULONG kWaitReasonWrUserRequest = 13; // thread parked on its window message queue

// Full SYSTEM_THREAD_INFORMATION layout. The SDK's winternl.h copy hides the timestamp fields
// behind Reserved1/Reserved2/Reserved3, while the kernel reports the full structure right after
// SYSTEM_PROCESS_INFORMATION (whose SDK definition already spans up to the thread array).
struct SystemThreadInfo {
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER CreateTime;
    ULONG WaitTime;
    PVOID StartAddress;
    CLIENT_ID ClientId;
    KPRIORITY Priority;
    LONG BasePriority;
    ULONG ContextSwitches;
    ULONG ThreadState;
    ULONG WaitReason;
};
static_assert(sizeof(SystemThreadInfo) == (sizeof(void*) == 8 ? 80 : 64),
              "SYSTEM_THREAD_INFORMATION natural layout");
static_assert(sizeof(SYSTEM_PROCESS_INFORMATION) == (sizeof(void*) == 8 ? 256 : 184),
              "SYSTEM_PROCESS_INFORMATION spans up to the trailing thread array");

using NtQsiFn = NTSTATUS (NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);

NtQsiFn QuerySystemInformationFn() noexcept {
    static const auto nt_qsi = []() -> NtQsiFn {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        return ntdll ? reinterpret_cast<NtQsiFn>(GetProcAddress(ntdll, "NtQuerySystemInformation")) : nullptr;
    }();
    return nt_qsi;
}

} // namespace

bool IsMessageLoopIdleWaitState(uint32_t thread_state, uint32_t wait_reason) noexcept {
    return thread_state == kThreadStateWaiting && wait_reason == kWaitReasonWrUserRequest;
}

ProcessStartupState ProbeProcessStartupState(DWORD pid, std::vector<uint8_t>& scratch) noexcept {
    if (pid <= 4) return ProcessStartupState::Gone;
    try {
        const auto nt_qsi = QuerySystemInformationFn();
        if (!nt_qsi) return ProcessStartupState::NotIdle;
        if (scratch.size() < 256 * 1024) scratch.resize(256 * 1024);
        constexpr NTSTATUS kStatusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);
        ULONG needed = 0;
        NTSTATUS st = kStatusInfoLengthMismatch;
        for (int attempt = 0; attempt < 6; ++attempt) {
            st = nt_qsi(SystemProcessInformation, scratch.data(),
                        static_cast<ULONG>(scratch.size()), &needed);
            if (st != kStatusInfoLengthMismatch) break;
            const size_t grown = needed > scratch.size()
                ? static_cast<size_t>(needed) + 64 * 1024
                : scratch.size() * 2;
            if (grown > 64 * 1024 * 1024) break;
            scratch.resize(grown);
        }
        if (st < 0) return ProcessStartupState::NotIdle;

        const uint8_t* base = scratch.data();
        const size_t limit = scratch.size();
        size_t offset = 0;
        for (;;) {
            if (offset + sizeof(SYSTEM_PROCESS_INFORMATION) > limit) break;
            const auto* pi = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(base + offset);
            const uint64_t pid_val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pi->UniqueProcessId));
            if (pid_val == pid) {
                // The initial thread is the oldest thread of the process; its CreateTime is the
                // closest to the process creation time.
                const auto* threads = reinterpret_cast<const SystemThreadInfo*>(
                    reinterpret_cast<const uint8_t*>(pi) + sizeof(SYSTEM_PROCESS_INFORMATION));
                const size_t threads_bytes =
                    static_cast<size_t>(pi->NumberOfThreads) * sizeof(SystemThreadInfo);
                // Guard against a truncated final entry in the snapshot buffer.
                const size_t entry_origin = static_cast<size_t>(reinterpret_cast<const uint8_t*>(threads) - base);
                if (entry_origin > limit || threads_bytes > limit - entry_origin) {
                    return ProcessStartupState::NotIdle;
                }
                const SystemThreadInfo* initial = nullptr;
                LARGE_INTEGER oldest{};
                for (ULONG i = 0; i < pi->NumberOfThreads; ++i) {
                    const SystemThreadInfo& thread = threads[i];
                    if (!initial || thread.CreateTime.QuadPart < oldest.QuadPart) {
                        initial = &thread;
                        oldest = thread.CreateTime;
                    }
                }
                if (!initial) return ProcessStartupState::Gone;
                return IsMessageLoopIdleWaitState(initial->ThreadState, initial->WaitReason)
                    ? ProcessStartupState::MessageLoopIdle
                    : ProcessStartupState::NotIdle;
            }
            if (pi->NextEntryOffset == 0 || pi->NextEntryOffset > limit - offset) break;
            offset += pi->NextEntryOffset;
        }
        return ProcessStartupState::Gone;
    } catch (...) {
        return ProcessStartupState::NotIdle;
    }
}

} // namespace pulse::dialog_broker