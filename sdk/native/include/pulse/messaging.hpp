#pragma once

#include "messaging.h"
#include "sdk.hpp"
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pulse::sdk {

// Views expire when the service or event handler returns.
struct Message {
    std::string_view sender_package;
    std::string_view name;
    std::string_view payload;
};

// Keep this object alive for the registration lifetime. Create, reset and
// destroy it on the owner UI thread, before the plugin instance is destroyed.
class MessageRegistration {
public:
    using Service = std::function<PulseStatus(const Message&, std::string&)>;
    using Event = std::function<void(const Message&)>;

    MessageRegistration() = default;
    ~MessageRegistration() { Reset(); }
    MessageRegistration(const MessageRegistration&) = delete;
    MessageRegistration& operator=(const MessageRegistration&) = delete;
    MessageRegistration(MessageRegistration&& other) noexcept { *this = std::move(other); }
    MessageRegistration& operator=(MessageRegistration&& other) noexcept {
        if (this != &other) {
            Reset();
            table_ = other.table_;
            token_ = std::exchange(other.token_, 0);
            callback_ = std::move(other.callback_);
        }
        return *this;
    }
    explicit operator bool() const noexcept { return token_ != 0; }
    void Reset() noexcept {
        if (!token_) return;
        const auto token = std::exchange(token_, 0);
        if (callback_->service) table_.unregister_service(table_.context, token);
        else table_.unsubscribe(table_.context, token);
        callback_.reset();
    }

private:
    friend class Messaging;

    static std::string_view Text(PulseStringView value) noexcept {
        return value.length ? std::string_view{value.data, value.length} : std::string_view{};
    }
    static Message Read(const PulseMessage& value) noexcept {
        return {Text(value.sender_package), Text(value.name), Text(value.payload)};
    }
    struct Callback : std::enable_shared_from_this<Callback> {
        Service service;
        Event event;

        static PulseStatus PULSE_CALL Invoke(void* user, const PulseMessage* value,
                                             PulseMessageReplyFn reply, void* context) noexcept {
            if (!user || !value || value->size < sizeof(PulseMessage) || !reply) return PULSE_ERROR_ARGUMENT;
            try {
                // A handler can reset its own registration.
                const auto self = static_cast<Callback*>(user)->shared_from_this();
                std::string result;
                const auto status = self->service(Read(*value), result);
                if (status != PULSE_OK) return status;
                if (result.size() > PULSE_MESSAGING_MAX_PAYLOAD_BYTES) return PULSE_ERROR_ARGUMENT;
                return reply(context, View(result));
            } catch (...) {
                return PULSE_ERROR_STATE;
            }
        }
        static void PULSE_CALL Notify(void* user, const PulseMessage* value) noexcept {
            if (!user || !value || value->size < sizeof(PulseMessage)) return;
            try {
                const auto self = static_cast<Callback*>(user)->shared_from_this();
                self->event(Read(*value));
            } catch (...) {}
        }
    };

    PulseMessagingV2 table_{};
    uint64_t token_ = 0;
    std::shared_ptr<Callback> callback_;
};

struct MessageServiceInfo {
    std::string package_id;
    std::string name;
};

// UI thread only. Retain the handle until completion. Destruction cancels
// delivery. The reply view is borrowed only while the result handler runs.
class MessageRequest {
public:
    using Result = std::function<void(PulseStatus, std::string_view)>;

    MessageRequest() = default;
    ~MessageRequest() { Cancel(); }
    MessageRequest(const MessageRequest&) = delete;
    MessageRequest& operator=(const MessageRequest&) = delete;
    MessageRequest(MessageRequest&&) noexcept = default;
    MessageRequest& operator=(MessageRequest&& other) noexcept {
        if (this != &other) {
            Cancel();
            callback_ = std::move(other.callback_);
        }
        return *this;
    }

    bool Pending() const noexcept { return callback_ && callback_->id != 0; }
    PulseStatus Cancel() noexcept {
        if (!Pending() || std::this_thread::get_id() != callback_->thread) return PULSE_ERROR_STATE;
        auto current = std::move(callback_);
        return current->cancel(current->context, current->id);
    }

private:
    friend class Messaging;
    struct Callback : std::enable_shared_from_this<Callback> {
        PulseMessageRequest id = 0;
        const std::thread::id thread = std::this_thread::get_id();
        void* context = nullptr;
        decltype(PulseMessagingV2::cancel) cancel = nullptr;
        Result result;

        static void PULSE_CALL Complete(void* user, PulseMessageRequest request, PulseStatus status,
                                        PulseStringView reply) noexcept {
            if (!user || !request) return;
            try {
                const auto self = static_cast<Callback*>(user)->shared_from_this();
                if (self->id != request) return;
                // The handler can reuse or destroy its handle.
                self->id = 0;
                auto handler = std::move(self->result);
                if (reply.length > PULSE_MESSAGING_MAX_PAYLOAD_BYTES || (reply.length && !reply.data))
                    status = PULSE_ERROR_ABI;
                handler(status, status == PULSE_OK && reply.length
                    ? std::string_view{reply.data, reply.length} : std::string_view{});
            } catch (...) {}
        }
    };
    std::shared_ptr<Callback> callback_;
};

class Messaging {
public:
    PulseStatus Open(const PulseHostV1& host) noexcept { return Open(Host(host)); }
    PulseStatus Open(const Host& host) noexcept {
        table_ = {};
        PulseMessagingV2 table{};
        const auto status = host.Query(PULSE_MESSAGING_INTERFACE_NAME, PULSE_MESSAGING_VERSION_2, table);
        if (status == PULSE_OK) {
            if (table.size < sizeof(table) || table.version != PULSE_MESSAGING_VERSION_2 ||
                !table.discover || !table.call_async || !table.cancel) return PULSE_ERROR_ABI;
        } else {
            if (status != PULSE_ERROR_ABI && status != PULSE_ERROR_UNAVAILABLE) return status;
            PulseMessagingV1 legacy{};
            const auto fallback = host.Query(PULSE_MESSAGING_INTERFACE_NAME, PULSE_MESSAGING_VERSION_1, legacy);
            if (fallback != PULSE_OK) return fallback;
            if (legacy.size < sizeof(legacy) || legacy.version != PULSE_MESSAGING_VERSION_1) return PULSE_ERROR_ABI;
            static_assert(offsetof(PulseMessagingV2, discover) == sizeof(PulseMessagingV1));
            table = {};
            std::memcpy(&table, &legacy, sizeof(legacy));
        }
        if (!table.register_service || !table.unregister_service || !table.call ||
            !table.subscribe || !table.unsubscribe || !table.publish) return PULSE_ERROR_ABI;
        table_ = table;
        return PULSE_OK;
    }

    bool SupportsV2() const noexcept { return table_.version == PULSE_MESSAGING_VERSION_2; }

    PulseStatus Discover(std::vector<MessageServiceInfo>& out, std::string_view target_package = {},
                         std::string_view service = {}) const noexcept {
        if (!table_.discover) return PULSE_ERROR_UNAVAILABLE;
        if (target_package.size() > PULSE_MESSAGING_MAX_NAME_BYTES || service.size() > PULSE_MESSAGING_MAX_NAME_BYTES)
            return PULSE_ERROR_ARGUMENT;
        std::vector<MessageServiceInfo> result;
        const auto status = table_.discover(table_.context, View(target_package), View(service), Collect, &result);
        if (status == PULSE_OK) out.swap(result);
        return status;
    }

    PulseStatus CallAsync(std::string_view target_package, std::string_view service, std::string_view payload,
                          MessageRequest::Result fn, MessageRequest& out) const {
        if (!table_.call_async) return PULSE_ERROR_UNAVAILABLE;
        if (out.Pending()) return PULSE_ERROR_STATE;
        if (!fn || target_package.size() > PULSE_MESSAGING_MAX_NAME_BYTES || service.empty() ||
            service.size() > PULSE_MESSAGING_MAX_NAME_BYTES || payload.size() > PULSE_MESSAGING_MAX_PAYLOAD_BYTES)
            return PULSE_ERROR_ARGUMENT;
        auto callback = std::make_shared<MessageRequest::Callback>();
        callback->context = table_.context;
        callback->cancel = table_.cancel;
        callback->result = std::move(fn);
        const auto status = table_.call_async(table_.context, View(target_package), View(service), View(payload),
                                              MessageRequest::Callback::Complete, callback.get(), &callback->id);
        if (status != PULSE_OK) return status;
        if (!callback->id) return PULSE_ERROR_ABI;
        out.callback_ = std::move(callback);
        return PULSE_OK;
    }

    PulseStatus RegisterService(std::string_view service, MessageRegistration::Service fn,
                                MessageRegistration& out) const {
        if (!table_.register_service) return PULSE_ERROR_UNAVAILABLE;
        if (!fn || service.empty() || service.size() > PULSE_MESSAGING_MAX_NAME_BYTES) return PULSE_ERROR_ARGUMENT;
        auto callback = std::make_shared<MessageRegistration::Callback>();
        callback->service = std::move(fn);
        out.Reset();
        uint64_t token = 0;
        const auto status = table_.register_service(table_.context, View(service), MessageRegistration::Callback::Invoke,
                                                     callback.get(), &token);
        if (status == PULSE_OK) {
            out.table_ = table_;
            out.token_ = token;
            out.callback_ = std::move(callback);
        }
        return status;
    }

    // An empty target selects a unique provider. On error, out is unchanged.
    PulseStatus Call(std::string_view target_package, std::string_view service,
                     std::string_view payload, std::string& out) const noexcept {
        if (!table_.call) return PULSE_ERROR_UNAVAILABLE;
        if (target_package.size() > PULSE_MESSAGING_MAX_NAME_BYTES || service.size() > PULSE_MESSAGING_MAX_NAME_BYTES ||
            payload.size() > PULSE_MESSAGING_MAX_PAYLOAD_BYTES) return PULSE_ERROR_ARGUMENT;
        std::string result;
        const auto status = table_.call(table_.context, View(target_package), View(service), View(payload), Receive, &result);
        if (status == PULSE_OK) out.swap(result);
        return status;
    }

    PulseStatus Subscribe(std::string_view topic, MessageRegistration::Event fn, MessageRegistration& out,
                          std::string_view sender_package = {}) const {
        if (!table_.subscribe) return PULSE_ERROR_UNAVAILABLE;
        if (!fn || topic.empty() || topic.size() > PULSE_MESSAGING_MAX_NAME_BYTES ||
            sender_package.size() > PULSE_MESSAGING_MAX_NAME_BYTES) return PULSE_ERROR_ARGUMENT;
        auto callback = std::make_shared<MessageRegistration::Callback>();
        callback->event = std::move(fn);
        out.Reset();
        uint64_t token = 0;
        const auto status = table_.subscribe(table_.context, View(topic), View(sender_package),
                                              MessageRegistration::Callback::Notify, callback.get(), &token);
        if (status == PULSE_OK) {
            out.table_ = table_;
            out.token_ = token;
            out.callback_ = std::move(callback);
        }
        return status;
    }

    PulseStatus Publish(std::string_view topic, std::string_view payload, std::string_view target_package = {},
                        uint32_t* delivered = nullptr) const noexcept {
        if (delivered) *delivered = 0;
        if (!table_.publish) return PULSE_ERROR_UNAVAILABLE;
        if (target_package.size() > PULSE_MESSAGING_MAX_NAME_BYTES || topic.size() > PULSE_MESSAGING_MAX_NAME_BYTES ||
            payload.size() > PULSE_MESSAGING_MAX_PAYLOAD_BYTES) return PULSE_ERROR_ARGUMENT;
        return table_.publish(table_.context, View(target_package), View(topic), View(payload), delivered);
    }

private:
    static PulseStatus PULSE_CALL Collect(void* user, const PulseMessageServiceInfo* service) noexcept {
        if (!user || !service || service->size < sizeof(PulseMessageServiceInfo) ||
            !service->package_id.data || !service->package_id.length ||
            service->package_id.length > PULSE_MESSAGING_MAX_NAME_BYTES || !service->name.data ||
            !service->name.length || service->name.length > PULSE_MESSAGING_MAX_NAME_BYTES) return PULSE_ERROR_ABI;
        try {
            static_cast<std::vector<MessageServiceInfo>*>(user)->push_back({
                std::string(MessageRegistration::Text(service->package_id)),
                std::string(MessageRegistration::Text(service->name))});
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus PULSE_CALL Receive(void* user, PulseStringView value) noexcept {
        if (!user || (value.length && !value.data) || value.length > PULSE_MESSAGING_MAX_PAYLOAD_BYTES)
            return PULSE_ERROR_ARGUMENT;
        try {
            static_cast<std::string*>(user)->assign(MessageRegistration::Text(value));
            return PULSE_OK;
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    PulseMessagingV2 table_{};
};

} // namespace pulse::sdk
