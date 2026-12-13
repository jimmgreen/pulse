#pragma once

// Lightweight cooperative cancellation scope for the active preview host
// decode request. Long-running decoders poll IsCurrentRequestCancelled() at
// natural phase boundaries to abort stale requests without killing the host.

#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>

namespace pulse::preview {

struct RequestCancelState {
    const std::atomic<uint32_t>* slot = nullptr;
    uint32_t request_id = 0;
};

inline RequestCancelState& CurrentRequestCancelState() noexcept {
    static thread_local RequestCancelState state;
    return state;
}

class RequestCancelScope {
public:
    RequestCancelScope(const std::atomic<uint32_t>* slot, uint32_t request_id) noexcept
        : prev_(std::exchange(CurrentRequestCancelState(), RequestCancelState{slot, request_id})),
          outer_(std::exchange(current_, this)) {}

    ~RequestCancelScope() noexcept {
        CurrentRequestCancelState() = prev_;
        current_ = outer_;
    }

    // The host keeps this scope through the response write. Defer at most
    // one expensive destruction to its end, still on the owning thread.
    // Outside a request or when occupied, release immediately.
    static void ReleaseAtRequestEnd(std::shared_ptr<void> resource) noexcept {
        if (current_ && !current_->retired_) current_->retired_ = std::move(resource);
    }

    RequestCancelScope(const RequestCancelScope&) = delete;
    RequestCancelScope& operator=(const RequestCancelScope&) = delete;

private:
    inline static thread_local RequestCancelScope* current_ = nullptr;
    RequestCancelState prev_;
    RequestCancelScope* outer_;
    std::shared_ptr<void> retired_;
};

inline bool IsCurrentRequestCancelled() noexcept {
    const auto& state = CurrentRequestCancelState();
    return state.slot != nullptr && state.request_id != 0 &&
           state.slot->load(std::memory_order_relaxed) == state.request_id;
}

} // namespace pulse::preview
