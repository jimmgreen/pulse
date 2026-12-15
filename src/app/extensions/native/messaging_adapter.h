#pragma once

#include "../../../../sdk/native/include/pulse/messaging.h"
#include "../runtime.h"
#include <functional>
#include <memory>

namespace pulse::extensions::native {

class MessagingAdapter {
public:
    MessagingAdapter(const CallerBinding& caller, std::function<bool()> live,
                     std::function<bool()> active = {}, std::function<void()> wake = {});
    ~MessagingAdapter();
    MessagingAdapter(const MessagingAdapter&) = delete;
    MessagingAdapter& operator=(const MessagingAdapter&) = delete;

    PulseStatus Query(uint32_t version, void* out, uint32_t size) const noexcept;
    void Poll() noexcept;
    bool Pending() const noexcept;
    void Close() noexcept;
    bool CallbackActive() const noexcept;

private:
    struct State;
    std::shared_ptr<State> state_;
};

} // namespace pulse::extensions::native
