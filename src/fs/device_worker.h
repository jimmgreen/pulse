// device_worker.h - The thread every DeviceSource call runs on.
//
// One STA thread, created on demand and gone after `idle_exit_ms` without
// work, so a PC without a phone never has it. A Shell / MTP call cannot be
// interrupted: when a task overruns its budget the thread is abandoned (it
// exits once that call returns, without running anything else) and the
// queued tasks move to a fresh thread, so one stuck phone call never blocks
// the next request. The UI only ever posts and gets results back by message.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>

namespace pulse::fs {

class DeviceWorker {
public:
    // At most two blocked predecessors plus a working STA. Refuse further
    // work while all three slots are stalled, until a driver call returns.
    static constexpr uint32_t kMaxLanes = 3;
    static constexpr uint32_t kMaxPending = 16;

    explicit DeviceWorker(uint32_t idle_exit_ms = 60000);
    ~DeviceWorker();
    DeviceWorker(const DeviceWorker&) = delete;
    DeviceWorker& operator=(const DeviceWorker&) = delete;

    // The budget starts on the STA, excluding queue time. on_failure is a
    // short terminal signal: timeout, rejected submission, or shutdown.
    // It can run inline, always outside the worker lock. A driver call
    // already in progress may still return later.
    void Post(std::function<void()> task, uint32_t budget_ms = 0,
              std::function<void()> on_failure = {});

    // Terminal: reject new work, notify waiters, then wait up to wait_ms
    // for the live lane. Never join a possibly stuck thread.
    void Stop(uint32_t wait_ms);

    // A timed-out task may return after its successor has published new
    // data. Only the live STA may commit results to a shared device cache.
    bool OnLiveThread() const;

    // Tests / diagnostics.
    bool HasThread() const;
    uint32_t ThreadsStarted() const;
    uint32_t ThreadsAbandoned() const;

    struct Core;

private:
    std::shared_ptr<Core> core_;
};

} // namespace pulse::fs
