// worker_client.h - host-side out-of-process RPC client & Job Object sandbox
// controller for pulse_7zip_worker.exe.
#pragma once
#include "engine.h"
#include "create_budget.h"
#include <cstddef>
#include <cstdint>
#include <string>

namespace worker_client {

// Overrides the worker only on this thread. Invalid paths fail closed; scoped
// requests never borrow or populate the extension's shared warm worker.
class ScopedWorkerExecutable final {
public:
    explicit ScopedWorkerExecutable(const std::wstring& absolute_exe);
    ~ScopedWorkerExecutable() noexcept;
    ScopedWorkerExecutable(const ScopedWorkerExecutable&) = delete;
    ScopedWorkerExecutable& operator=(const ScopedWorkerExecutable&) = delete;
    ScopedWorkerExecutable(ScopedWorkerExecutable&&) = delete;
    ScopedWorkerExecutable& operator=(ScopedWorkerExecutable&&) = delete;

private:
    std::wstring executable_;
    const std::wstring* previous_ = nullptr;
};

struct WorkerLimits {
    size_t preview_memory_bytes = 512ull * 1024u * 1024u;
    size_t task_memory_bytes = create_budget::kDefaultBytes;
    uint32_t preview_hard_timeout_slack_ms = 2500u;
    uint32_t task_hard_timeout_ms = 0u;  // 0 = governed by Budget::max_duration_ms + cooperative cancel
    uint32_t cancel_grace_ms = 500u;
    bool allow_fault_injection = false;
    bool adaptive_create_memory = true;
};

void ConfigureForTests(const WorkerLimits& limits) noexcept;
void ResetForTests() noexcept;
uint32_t WarmWorkerPidForTests() noexcept;
uint64_t GrantedCreateBytesForTests() noexcept;

enum class FaultKind {
    CrashAccessViolation,
    HangInfinite,
    ExceedMemory,
    OversizeFrame,
    WrongGeneration,
};

struct FaultOutcome {
    engine::Status status = engine::Status::IoError;
    std::string error;
    uint32_t worker_pid = 0;
};

FaultOutcome RunFaultForTests(FaultKind kind,
                              uint64_t param_bytes = 0,
                              const std::wstring& lock_file = {},
                              const engine::Cancelled& cancelled = {},
                              bool use_warm_preview_slot = true);

} // namespace worker_client
