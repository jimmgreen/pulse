#pragma once

#include <windows.h>
#include <cstdint>
#include <vector>

namespace pulse::dialog_broker {

// Startup phase of a process, derived from one SystemProcessInformation snapshot.
enum class ProcessStartupState : uint8_t {
    // The initial thread is not parked in a window message loop. The process is either
    // still inside loader/CRT initialization or has not reached its message loop yet.
    NotIdle = 0,
    // The initial thread is waiting for window messages (KWAIT_REASON WrUserRequest).
    // Equivalent to the "started and waiting for input" state WaitForInputIdle observes.
    MessageLoopIdle = 1,
    // The PID is not present in the snapshot (already exited).
    Gone = 2,
};

// Classifies a SYSTEM_THREAD_INFORMATION (ThreadState, WaitReason) pair.
// Kernel-reported, session-neutral state: works from the session-0 broker service for
// interactive-session targets, unlike WaitForInputIdle.
bool IsMessageLoopIdleWaitState(uint32_t thread_state, uint32_t wait_reason) noexcept;

// Probes whether `pid`'s initial thread (oldest thread in the snapshot) has reached its
// message loop. Reuses `scratch` to avoid per-call snapshot allocations.
ProcessStartupState ProbeProcessStartupState(DWORD pid, std::vector<uint8_t>& scratch) noexcept;

} // namespace pulse::dialog_broker