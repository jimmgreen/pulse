#pragma once

#include "messaging.h"
#include "sdk.hpp"
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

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

    PulseMessagingV1 table_{};
    uint64_t token_ = 0;
    std::shared_ptr<Callback> callback_;
};

class Messaging {
public:
    PulseStatus Open(const PulseHostV1& host) noexcept { return Open(Host(host)); }
    PulseStatus Open(const Host& host) noexcept {
        table_ = {};
        PulseMessagingV1 table{};
        const auto status = host.Query(PULSE_MESSAGING_INTERFACE_NAME, PULSE_MESSAGING_VERSION_1, table);
        if (status != PULSE_OK) return status;
        if (table.size < sizeof(table) || table.version != PULSE_MESSAGING_VERSION_1 ||
            !table.register_service || !table.unregister_service || !table.call ||
            !table.subscribe || !table.unsubscribe || !table.publish) return PULSE_ERROR_ABI;
        table_ = table;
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

    PulseMessagingV1 table_{};
};

} // namespace pulse::sdk
