#pragma once

#include "fileops.h"
#include "sdk.hpp"
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace pulse::sdk {

// Owner UI thread only. Observing a result leaves it available to FileOpsClient.
class OperationQueueClient {
public:
    using Handler = std::function<void(const PulseFileOperationQueueEvent&)>;

    class Subscription {
    public:
        Subscription() = default;
        ~Subscription() { Reset(); }
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        Subscription(Subscription&& other) noexcept { *this = std::move(other); }
        Subscription& operator=(Subscription&& other) noexcept {
            if (this != &other) {
                Reset();
                context_ = other.context_;
                unsubscribe_ = other.unsubscribe_;
                token_ = std::exchange(other.token_, 0);
                callback_ = std::move(other.callback_);
            }
            return *this;
        }
        explicit operator bool() const noexcept { return token_ != 0; }
        void Reset() noexcept {
            if (token_) unsubscribe_(context_, std::exchange(token_, 0));
            callback_.reset();
        }
    private:
        friend class OperationQueueClient;
        struct Callback : std::enable_shared_from_this<Callback> {
            Handler handler;
            static void PULSE_CALL Notify(void* user, const PulseFileOperationQueueEvent* event) noexcept {
                if (!user || !event || event->size < sizeof(*event) || event->count > PULSE_FILEOPS_QUEUE_MAX_REQUESTS ||
                    (event->count && !event->entries)) return;
                try {
                    const auto self = static_cast<Callback*>(user)->shared_from_this();
                    self->handler(*event);
                } catch (...) {}
            }
        };
        void* context_ = nullptr;
        decltype(PulseFileOpsV5::unsubscribe) unsubscribe_ = nullptr;
        PulseFileOperationSubscription token_ = 0;
        std::shared_ptr<Callback> callback_;
    };

    static std::optional<OperationQueueClient> TryQuery(const Host& host) noexcept {
        PulseFileOpsV5 table{};
        if (host.Query(PULSE_FILEOPS_INTERFACE_NAME, PULSE_FILEOPS_VERSION_5, table) != PULSE_OK ||
            table.size < sizeof(table) || table.version != PULSE_FILEOPS_VERSION_5 ||
            !table.list || !table.peek || !table.release || !table.cancel || !table.subscribe || !table.unsubscribe)
            return std::nullopt;
        return OperationQueueClient(table);
    }

    PulseStatus List(std::vector<PulseFileOperationQueueEntry>& out) const {
        std::array<PulseFileOperationQueueEntry, PULSE_FILEOPS_QUEUE_MAX_REQUESTS> entries{};
        uint32_t count = 0;
        const auto status = table_.list(table_.context, entries.data(), static_cast<uint32_t>(entries.size()), &count);
        if (status != PULSE_OK) return status;
        if (count > entries.size()) return PULSE_ERROR_ABI;
        out.assign(entries.begin(), entries.begin() + count);
        return PULSE_OK;
    }
    PulseStatus Peek(PulseFileOperationRequestId request, PulseFileOperation& out) const noexcept {
        PulseFileOperation value{};
        value.size = sizeof(value);
        const auto status = table_.peek(table_.context, request, &value);
        if (status == PULSE_OK) out = value;
        return status;
    }
    PulseStatus Release(PulseFileOperationRequestId request) const noexcept {
        return table_.release(table_.context, request);
    }
    PulseStatus Cancel(PulseFileOperationRequestId request) const noexcept {
        return table_.cancel(table_.context, request);
    }

    // Keep the subscription alive. Event entries are borrowed until callback return.
    PulseStatus Subscribe(Handler fn, Subscription& out) const {
        if (!fn) return PULSE_ERROR_ARGUMENT;
        auto callback = std::make_shared<Subscription::Callback>();
        callback->handler = std::move(fn);
        out.Reset();
        PulseFileOperationSubscription token = 0;
        const auto status = table_.subscribe(table_.context, Subscription::Callback::Notify, callback.get(), &token);
        if (status != PULSE_OK) return status;
        if (!token) return PULSE_ERROR_ABI;
        out.context_ = table_.context;
        out.unsubscribe_ = table_.unsubscribe;
        out.token_ = token;
        out.callback_ = std::move(callback);
        return PULSE_OK;
    }

private:
    explicit OperationQueueClient(const PulseFileOpsV5& table) noexcept : table_(table) {}
    PulseFileOpsV5 table_{};
};

} // namespace pulse::sdk
