#pragma once

#include "pdf_page_store.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace pulse::preview::pdf_store {

// Compress and encrypt on a separate thread, never inside a PDFium callback.
// One pending image may be replaced by a more recent view. Both it and the
// active write borrow immutable raster storage from the document LRU.
class Writer {
public:
    ~Writer() { Stop(); }

    void Queue(const Key& key, std::shared_ptr<const Image> image) noexcept {
        if (IsCurrentRequestCancelled()) return;
        try {
            std::lock_guard lock(mutex_);
            if (!worker_.joinable()) {
                stopping_ = false;
                worker_ = std::thread([this] { Run(); });
            }
            key_ = key;
            pending_ = std::move(image);
            ready_.notify_one();
        } catch (...) {
            // The source bitmap is still usable when a worker cannot start.
        }
    }

    // Called from the serial host at shutdown or explicit document reset.
    void Stop() noexcept {
        if (!worker_.joinable()) return;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

private:
    void Run() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
            std::unique_lock lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || pending_; });
            if (!pending_) return;
            const auto key = key_;
            auto image = std::move(pending_);
            lock.unlock();
            Save(key, *image);
        }
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::thread worker_;
    bool stopping_ = false;
    Key key_{};
    std::shared_ptr<const Image> pending_;
};

} // namespace pulse::preview::pdf_store
