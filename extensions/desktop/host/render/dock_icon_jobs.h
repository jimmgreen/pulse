#pragma once

#include "host/render/liquid_dock_bar.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <thread>

namespace pulse::desktop::render {

struct DockIconPixels {
    UINT width = 0, height = 0;
    std::vector<uint32_t> pixels;
    uint32_t accent = 0;
    HWND missed_window = nullptr;
};

// The worker owns its apartment and produces plain pixels only. A renderer reset
// cancels its mailbox without waiting on a slow Shell extension or foreign HWND.
class DockIconJobs : public std::enable_shared_from_this<DockIconJobs> {
public:
    struct Job {
        std::wstring key;
        uint64_t serial;
        DockBarItem source;
        DockIconPixels result;
        bool retried = false;
    };
    using Decode = DockIconPixels (*)(IWICImagingFactory*, const DockBarItem&, const std::atomic_bool*);
    DockIconJobs(HWND owner, Decode decode) : owner_(owner), decode_(decode) {}

    bool Submit(Job job) {
        std::lock_guard lock(mutex_);
        if (cancelled_ || todo_.size() >= 128) return false;
        todo_.push_back(std::move(job));
        if (!running_) {
            try {
                std::thread([self = shared_from_this()] { self->Run(); }).detach();
                running_ = true;
            } catch (...) {
                todo_.pop_back();
                return false;
            }
        }
        wake_.notify_one();
        return true;
    }

    void Take(std::list<Job>& dest) {
        std::lock_guard lock(mutex_);
        dest.splice(dest.end(), done_);
        notified_ = false;
        wake_.notify_one();
    }

    void Cancel() noexcept {
        std::lock_guard lock(mutex_);
        cancelled_ = true;
        todo_.clear();
        done_.clear();
        wake_.notify_one();
    }

private:
    friend struct DockCacheTestAccess;
    void Run() {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(co))
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        std::list<Job> current;
        std::unique_lock lock(mutex_);
        while (!cancelled_) {
            // Limit outstanding decoded surfaces even when the UI is busy.
            const bool retry_post = !notified_ && !done_.empty();
            const auto delay = retry_post ? std::chrono::milliseconds(250) : std::chrono::seconds(3);
            if (!wake_.wait_for(lock, delay, [&] {
                    return cancelled_ || (!todo_.empty() && done_.size() < 12);
                })) {
                // A full message queue can reject the very last completion. Keep
                // its pixels until delivery or cancellation, even without new jobs.
                if (!notified_ && !done_.empty())
                    notified_ = PostMessageW(owner_, kDockIconsReady, 0, 0) != FALSE;
                if (todo_.empty() && (done_.empty() || notified_)) break;
                continue;
            }
            if (cancelled_) break;
            current.splice(current.end(), todo_, todo_.begin());
            lock.unlock();
            auto& job = current.front();
            try {
                if (wic) job.result = decode_(wic.Get(), job.source, &cancelled_);
            } catch (...) {
                job.result = {};
            }
            lock.lock();
            if (cancelled_) break;
            done_.splice(done_.end(), current);
            if (!notified_) notified_ = PostMessageW(owner_, kDockIconsReady, 0, 0) != FALSE;
        }
        running_ = false;
        lock.unlock();
        wic.Reset();
        if (SUCCEEDED(co)) CoUninitialize();
    }

    HWND owner_;
    Decode decode_;
    std::atomic_bool cancelled_ = false;
    bool running_ = false;
    bool notified_ = false;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::list<Job> todo_, done_;
};

} // namespace pulse::desktop::render
