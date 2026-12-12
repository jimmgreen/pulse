// dock_stack_loader.h - One active job, one replaceable request. Only value data crosses
// the thread boundary. The popup polls its own mailbox, so a late Shell reply never touches an HWND.
#pragma once

#include "host/overlays/dock_stack_popup.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace pulse::desktop::overlays {

struct DockStackListing {
    std::vector<DockStackEntry> entries;
    DWORD error = ERROR_SUCCESS;
};

DockStackListing ReadDockStackFolder(const std::wstring& folder, DockStackSort sort, std::stop_token stop = {});

struct DockStackRange {
    int first = 0;
    int end = 0;
    bool operator==(const DockStackRange&) const = default;
};

inline DockStackRange VisibleDockStackRange(int count, int cols, int rows, float row_height, float scroll) {
    if (count <= 0 || cols <= 0 || rows <= 0 || row_height <= 0.0f) return {};
    const int row = static_cast<int>(std::max(0.0f, scroll) / row_height);
    const int extra = scroll > row * row_height ? 1 : 0;
    return {std::min(count, row * cols), std::min(count, (row + rows + extra) * cols)};
}

template<typename Result>
class DockStackLoader {
    struct State;
public:
    class Job {
    public:
        std::stop_token stop;
        bool Publish(Result value) const {
            std::lock_guard lock(state_.mutex);
            if (stop.stop_requested()) return false;
            state_.ready.push_back(std::move(value));
            return true;
        }
    private:
        friend class DockStackLoader;
        Job(std::stop_token token, State& state) : stop(std::move(token)), state_(state) {}
        State& state_;
    };
    using Task = std::function<void(const Job&)>;

    DockStackLoader() = default;
    DockStackLoader(const DockStackLoader&) = delete;
    DockStackLoader& operator=(const DockStackLoader&) = delete;

    ~DockStackLoader() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard lock(state_->mutex);
            CancelLocked();
            state_->quit = true;
        }
        state_->wake.notify_all();
        // A third-party thumbnail provider can ignore cancellation. The worker owns its State
        // and value-only task until it returns, even if the desktop host has stopped pumping.
        if (WaitForSingleObject(thread_.native_handle(), 150) == WAIT_OBJECT_0) thread_.join();
        else thread_.detach();
    }

    bool Start(Task task) {
        std::lock_guard lock(state_->mutex);
        CancelLocked();
        if (!thread_.joinable()) {
            try {
                thread_ = std::thread(Run, state_);
            } catch (const std::system_error&) {
                return false;
            }
        }
        state_->source = std::stop_source{};
        state_->pending = std::move(task);
        state_->wake.notify_one();
        return true;
    }

    void Cancel() {
        std::lock_guard lock(state_->mutex);
        CancelLocked();
    }

    bool Ready() const {
        std::lock_guard lock(state_->mutex);
        return !state_->ready.empty() || state_->failed;
    }

    bool Take(std::vector<Result>& out) {
        out.clear();
        std::lock_guard lock(state_->mutex);
        out.swap(state_->ready);
        return !std::exchange(state_->failed, false);
    }

    // Only tests / offscreen snapshots wait. Visible windows consume results on their own timers.
    bool Wait(std::chrono::milliseconds timeout = std::chrono::seconds(30)) {
        std::unique_lock lock(state_->mutex);
        return state_->wake.wait_for(lock, timeout, [&] { return !state_->pending && !state_->busy; });
    }

private:
    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        std::stop_source source;
        Task pending;
        std::vector<Result> ready;
        bool busy = false;
        bool quit = false;
        bool failed = false;
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
    std::thread thread_;

    void CancelLocked() {
        const bool first_stop = state_->source.request_stop();
        state_->pending = {};
        state_->ready.clear();
        state_->failed = false;
        if (first_stop && state_->busy) CancelSynchronousIo(thread_.native_handle());
    }

    static void Run(std::shared_ptr<State> state) {
        std::unique_lock lock(state->mutex);
        while (true) {
            state->wake.wait(lock, [&] { return state->quit || state->pending; });
            if (state->quit) return;
            const Job job(state->source.get_token(), *state);
            Task task = std::exchange(state->pending, {});
            state->busy = true;
            lock.unlock();
            bool failed = false;
            try {
                task(job);
            } catch (...) {
                failed = true;
            }
            task = {};
            lock.lock();
            if (!job.stop.stop_requested()) state->failed = failed;
            state->busy = false;
            state->wake.notify_all();
        }
    }
};

} // namespace pulse::desktop::overlays
