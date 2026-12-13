// device_worker.cpp - On-demand STA thread for device calls (device_worker.h).
#include "device_worker.h"

#include <windows.h>
#include <objbase.h>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace pulse::fs {

namespace {

struct Task {
    std::function<void()> run;
    uint32_t budget_ms = 0;
    std::function<void()> on_failure;
};

// Retired lanes finish only their active call. They still occupy a slot:
// a driver that never returns must not cause unbounded STA creation.
struct Lane {
    std::condition_variable cv;
    std::deque<Task> queue;
    std::thread::id thread_id;
    std::function<void()> fail_running;
    bool running = false;
    bool exited = false;
};

void Reject(std::deque<Task>& pending) {
    for (auto& task : pending)
        if (task.on_failure) task.on_failure();
}

} // namespace

struct DeviceWorker::Core {
    std::mutex mutex;
    std::condition_variable exited_cv;
    std::shared_ptr<Lane> live;
    uint32_t idle_exit_ms = 60000;
    uint32_t in_use = 0;
    uint32_t started = 0;
    uint32_t abandoned = 0;
    bool stopped = false;
};

namespace {

void LaneLoop(std::shared_ptr<DeviceWorker::Core> core, std::shared_ptr<Lane> lane);

// Caller holds core->mutex. A temporary inability to create a replacement
// must be reported to waiters just like hitting the capacity limit.
std::shared_ptr<Lane> StartLaneLocked(const std::shared_ptr<DeviceWorker::Core>& core) {
    if (core->stopped || core->in_use >= DeviceWorker::kMaxLanes) return {};
    auto lane = std::make_shared<Lane>();
    try {
        std::thread(LaneLoop, core, lane).detach();
    } catch (const std::system_error&) {
        return {};
    }
    core->live = lane;
    ++core->in_use;
    ++core->started;
    return lane;
}

struct BudgetCheck {
    std::shared_ptr<DeviceWorker::Core> core;
    std::shared_ptr<Lane> lane;
};

void CALLBACK BudgetExpired(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
    const auto& [core, lane] = *static_cast<BudgetCheck*>(context);
    std::function<void()> failed;
    std::deque<Task> pending;
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        if (core->live != lane || !lane->running) return;
        ++core->abandoned;
        core->live.reset();
        failed = std::move(lane->fail_running);
        pending.swap(lane->queue);
        if (!pending.empty()) {
            if (auto fresh = StartLaneLocked(core)) fresh->queue.swap(pending);
        }
    }
    // A callback can wake a caller that immediately posts again.
    if (failed) failed();
    Reject(pending);
}

void LaneLoop(std::shared_ptr<DeviceWorker::Core> core, std::shared_ptr<Lane> lane) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    BudgetCheck check{core, lane};
    PTP_TIMER timer = CreateThreadpoolTimer(BudgetExpired, &check, nullptr);
    std::unique_lock<std::mutex> lock(core->mutex);
    lane->thread_id = std::this_thread::get_id();
    while (core->live == lane) {
        if (lane->queue.empty()) {
            const bool woke = lane->cv.wait_for(lock, std::chrono::milliseconds(core->idle_exit_ms), [&] {
                return !lane->queue.empty() || core->live != lane;
            });
            if (!woke) break;
            continue;
        }
        Task task = std::move(lane->queue.front());
        lane->queue.pop_front();
        if (FAILED(com) || (task.budget_ms && !timer)) {
            // Never run a budgeted driver call without its watchdog.
            lock.unlock();
            if (task.on_failure) task.on_failure();
            task = {};
            lock.lock();
            continue;
        }
        lane->running = true;
        lane->fail_running = std::move(task.on_failure);
        lock.unlock();
        if (task.budget_ms) {
            ULARGE_INTEGER due{};
            due.QuadPart = static_cast<ULONGLONG>(-static_cast<LONGLONG>(task.budget_ms) * 10000);
            FILETIME ft{due.LowPart, due.HighPart};
            SetThreadpoolTimer(timer, &ft, 0, 0);
        }
        if (task.run) task.run();
        lock.lock();
        lane->running = false;
        task.on_failure = std::move(lane->fail_running);
        lock.unlock();
        if (task.budget_ms) {
            // Drain on this STA, never the UI. No old callback may see a
            // later task as running. One timer per lane, not one per post.
            SetThreadpoolTimer(timer, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(timer, TRUE);
        }
        task = {};  // release captured state outside the worker lock
        lock.lock();
    }
    if (core->live == lane) core->live.reset();
    lock.unlock();
    if (timer) CloseThreadpoolTimer(timer);
    if (SUCCEEDED(com)) CoUninitialize();
    lock.lock();
    --core->in_use;
    lane->exited = true;
    core->exited_cv.notify_all();
}

} // namespace

DeviceWorker::DeviceWorker(uint32_t idle_exit_ms) : core_(std::make_shared<Core>()) {
    core_->idle_exit_ms = idle_exit_ms;
}

DeviceWorker::~DeviceWorker() { Stop(0); }

void DeviceWorker::Post(std::function<void()> task, uint32_t budget_ms, std::function<void()> on_failure) {
    {
        std::lock_guard<std::mutex> lock(core_->mutex);
        auto lane = core_->live ? core_->live : StartLaneLocked(core_);
        if (lane && lane->queue.size() < kMaxPending) {
            lane->queue.push_back({std::move(task), budget_ms, std::move(on_failure)});
            lane->cv.notify_one();
            return;
        }
    }
    if (on_failure) on_failure();
}

bool DeviceWorker::OnLiveThread() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->live && core_->live->thread_id == std::this_thread::get_id();
}

void DeviceWorker::Stop(uint32_t wait_ms) {
    std::deque<Task> pending;
    std::unique_lock<std::mutex> lock(core_->mutex);
    core_->stopped = true;
    auto lane = std::move(core_->live);
    if (!lane) return;
    pending.swap(lane->queue);
    auto failed = std::move(lane->fail_running);
    lane->cv.notify_one();
    lock.unlock();
    if (failed) failed();
    Reject(pending);
    if (wait_ms) {
        lock.lock();
        core_->exited_cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return lane->exited; });
    }
}

bool DeviceWorker::HasThread() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->live && !core_->live->exited;
}

uint32_t DeviceWorker::ThreadsStarted() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->started;
}

uint32_t DeviceWorker::ThreadsAbandoned() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->abandoned;
}

} // namespace pulse::fs
