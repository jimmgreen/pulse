#include "messaging_adapter.h"
#include "crash_guard.h"
#include <atomic>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pulse::extensions::native {
namespace {

uint64_t NextToken() noexcept {
    static std::atomic<uint64_t> next{0};
    auto current = next.load();
    while (current != UINT64_MAX) {
        if (next.compare_exchange_weak(current, current + 1)) return current + 1;
    }
    return 0;
}

PulseStringView View(const std::string& text) noexcept {
    return {text.data(), static_cast<uint32_t>(text.size())};
}

std::string_view Text(PulseStringView text) noexcept {
    return text.length ? std::string_view{text.data, text.length} : std::string_view{};
}

bool Name(PulseStringView value, bool optional = false) noexcept {
    if (!value.length) return optional;
    return value.data && value.length <= PULSE_MESSAGING_MAX_NAME_BYTES &&
        publish_trust_detail::ValidPackageId(Text(value));
}

bool Payload(PulseStringView value) noexcept {
    return !value.length || (value.data && value.length <= PULSE_MESSAGING_MAX_PAYLOAD_BYTES &&
        !std::memchr(value.data, 0, value.length) &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data, static_cast<int>(value.length), nullptr, 0) > 0);
}

struct ReplyBuffer {
    DWORD thread = GetCurrentThreadId();
    bool written = false;
    PulseStatus status = PULSE_ERROR_STATE;
    std::string value;

    static PulseStatus PULSE_CALL Write(void* context, PulseStringView text) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        auto& buffer = *static_cast<ReplyBuffer*>(context);
        if (buffer.thread != GetCurrentThreadId()) return PULSE_ERROR_STATE;
        if (std::exchange(buffer.written, true)) return buffer.status = PULSE_ERROR_STATE;
        if (!Payload(text)) return buffer.status = PULSE_ERROR_ARGUMENT;
        try {
            buffer.value.assign(Text(text));
            return buffer.status = PULSE_OK;
        } catch (...) {
            return buffer.status = PULSE_ERROR_STATE;
        }
    }
};

struct BusyScope {
    explicit BusyScope(bool& flag) : busy(flag) { busy = true; }
    ~BusyScope() { busy = false; }
    bool& busy;
};

} // namespace

struct MessagingAdapter::State : std::enable_shared_from_this<State> {
    struct Entry {
        std::weak_ptr<State> session;
        std::string name;
        std::string sender;
        PulseMessageServiceFn service;
        PulseMessageEventFn event;
        void* user;
    };

    // Only the owning UI thread ever touches registrations or plugin callbacks.
    static auto& Entries() {
        static thread_local std::map<uint64_t, Entry> entries;
        return entries;
    }
    inline static thread_local bool dispatching = false;

    const DWORD thread = GetCurrentThreadId();
    const authorization::OwnerHandle owner;
    const std::string package;
    std::function<bool()> live;
    std::function<bool()> active;
    bool closed = false;
    bool busy = false;

    State(const CallerBinding& caller, std::function<bool()> valid, std::function<bool()> activated)
        : owner(caller.Owner()), package(caller.Package().id), live(std::move(valid)), active(std::move(activated)) {}

    bool Live() const { return thread == GetCurrentThreadId() && !closed && live && live(); }
    bool Activated() const { return !active || active(); }

    std::shared_ptr<State> Peer(const Entry& entry, std::string_view target) const {
        auto peer = entry.session.lock();
        if (!peer || peer->owner != owner || peer->package == package ||
            (!target.empty() && target != peer->package) || !peer->Live() || !peer->Activated()) return {};
        return peer;
    }

    template<class F>
    static PulseStatus Guard(void* context, F action) noexcept {
        if (!context) return PULSE_ERROR_ARGUMENT;
        try {
            const auto self = static_cast<State*>(context)->shared_from_this();
            if (!self->Live()) return PULSE_ERROR_STATE;
            return action(*self);
        } catch (...) {
            return PULSE_ERROR_STATE;
        }
    }

    static PulseStatus Add(void* context, PulseStringView name, PulseStringView sender,
                           PulseMessageServiceFn service, PulseMessageEventFn event, void* user, uint64_t* out) noexcept {
        if (out) *out = 0;
        return Guard(context, [&](State& self) -> PulseStatus {
            if (!out || (!service && !event) || !Name(name) || !Name(sender, true)) return PULSE_ERROR_ARGUMENT;
            size_t count = 0;
            for (const auto& [token, entry] : Entries()) {
                if (!!entry.service != !!service) continue;
                const auto session = entry.session.lock();
                if (!session || session->owner != self.owner || session->package != self.package || !session->Live())
                    continue;
                if (service && entry.name == Text(name)) return PULSE_ERROR_STATE;
                ++count;
            }
            if (count >= (service ? PULSE_MESSAGING_MAX_SERVICES : PULSE_MESSAGING_MAX_SUBSCRIPTIONS))
                return PULSE_ERROR_UNAVAILABLE;
            const auto token = NextToken();
            if (!token) return PULSE_ERROR_UNAVAILABLE;
            Entries().emplace(token, Entry{self.weak_from_this(), std::string(Text(name)), std::string(Text(sender)),
                                           service, event, user});
            *out = token;
            return PULSE_OK;
        });
    }

    static PulseStatus Remove(void* context, uint64_t token, bool service) noexcept {
        return Guard(context, [&](State& self) -> PulseStatus {
            auto& entries = Entries();
            const auto found = entries.find(token);
            if (found == entries.end() || found->second.session.lock().get() != &self ||
                (found->second.service != nullptr) != service) return PULSE_ERROR_ARGUMENT;
            entries.erase(found);
            return PULSE_OK;
        });
    }

    static PulseStatus PULSE_CALL RegisterService(void* context, PulseStringView name, PulseMessageServiceFn callback,
                                                  void* user, PulseMessageRegistration* out) noexcept {
        return Add(context, name, {}, callback, nullptr, user, out);
    }
    static PulseStatus PULSE_CALL UnregisterService(void* context, PulseMessageRegistration token) noexcept {
        return Remove(context, token, true);
    }
    static PulseStatus PULSE_CALL Subscribe(void* context, PulseStringView topic, PulseStringView sender,
                                            PulseMessageEventFn callback, void* user, PulseMessageSubscription* out) noexcept {
        return Add(context, topic, sender, nullptr, callback, user, out);
    }
    static PulseStatus PULSE_CALL Unsubscribe(void* context, PulseMessageSubscription token) noexcept {
        return Remove(context, token, false);
    }

    template<class F>
    static PulseStatus Dispatch(void* context, PulseStringView target, PulseStringView name,
                                PulseStringView payload, F deliver) noexcept {
        return Guard(context, [&](State& self) -> PulseStatus {
            if (dispatching || !self.Activated()) return PULSE_ERROR_STATE;
            if (!Name(target, true) || !Name(name) || !Payload(payload)) return PULSE_ERROR_ARGUMENT;
            const BusyScope prevent_recursion(dispatching);
            const BusyScope hold_sender(self.busy);
            // A callback may pump messages, close either session or release caller-owned strings.
            const std::string destination(Text(target)), key(Text(name)), body(Text(payload));
            const PulseMessage message{sizeof(PulseMessage), 0, View(self.package), View(key), View(body)};
            return deliver(self, destination, message);
        });
    }

    static PulseStatus PULSE_CALL Call(void* context, PulseStringView target, PulseStringView name, PulseStringView payload,
                                       PulseMessageReplyFn on_reply, void* user) noexcept {
        if (!on_reply) return PULSE_ERROR_ARGUMENT;
        return Dispatch(context, target, name, payload,
            [&](State& self, std::string_view destination, const PulseMessage& message) -> PulseStatus {
                std::shared_ptr<State> provider;
                PulseMessageServiceFn invoke = nullptr;
                void* instance = nullptr;
                for (const auto& [token, entry] : Entries()) {
                    if (!entry.service || entry.name != Text(message.name)) continue;
                    auto peer = self.Peer(entry, destination);
                    if (!peer) continue;
                    if (provider) return PULSE_ERROR_UNAVAILABLE;
                    provider = std::move(peer);
                    invoke = entry.service;
                    instance = entry.user;
                }
                if (!provider) return PULSE_ERROR_UNAVAILABLE;
                ReplyBuffer reply;
                {
                    const BusyScope hold_provider(provider->busy);
                    const crash_guard::CallScope scope(provider->package.c_str());
                    const auto status = invoke(instance, &message, ReplyBuffer::Write, &reply);
                    if (status != PULSE_OK) return status;
                }
                if (reply.status != PULSE_OK) return reply.status;
                if (!self.Live() || !self.Activated() || !provider->Live() || !provider->Activated())
                    return PULSE_ERROR_STATE;
                const crash_guard::CallScope scope(self.package.c_str());
                return on_reply(user, View(reply.value));
            });
    }

    static PulseStatus PULSE_CALL Publish(void* context, PulseStringView target, PulseStringView topic,
                                          PulseStringView payload, uint32_t* out) noexcept {
        if (out) *out = 0;
        return Dispatch(context, target, topic, payload,
            [&](State& self, std::string_view destination, const PulseMessage& message) -> PulseStatus {
                // Snapshot handles only. A callback can revoke itself or any later subscription.
                std::vector<uint64_t> pending;
                auto& entries = Entries();
                for (const auto& [token, entry] : entries) {
                    if (entry.event && entry.name == Text(message.name) &&
                        (entry.sender.empty() || entry.sender == self.package) && self.Peer(entry, destination))
                        pending.push_back(token);
                }
                for (const auto token : pending) {
                    const auto found = entries.find(token);
                    if (found == entries.end()) continue;
                    auto peer = self.Peer(found->second, destination);
                    if (!peer) continue;
                    {
                        const BusyScope hold_subscriber(peer->busy);
                        const crash_guard::CallScope scope(peer->package.c_str());
                        found->second.event(found->second.user, &message);
                    }
                    if (out) ++*out;
                    if (!self.Live() || !self.Activated()) return PULSE_ERROR_STATE;
                }
                return PULSE_OK;
            });
    }
};

MessagingAdapter::MessagingAdapter(const CallerBinding& caller, std::function<bool()> live, std::function<bool()> active)
    : state_(std::make_shared<State>(caller, std::move(live), std::move(active))) {}

MessagingAdapter::~MessagingAdapter() { Close(); }

PulseStatus MessagingAdapter::Query(uint32_t version, void* out, uint32_t size) const noexcept {
    return State::Guard(state_.get(), [&](State& self) -> PulseStatus {
        if (version != PULSE_MESSAGING_VERSION_1) return PULSE_ERROR_ABI;
        if (!out || size < sizeof(PulseMessagingV1)) return PULSE_ERROR_ARGUMENT;
        const PulseMessagingV1 table{sizeof(PulseMessagingV1), PULSE_MESSAGING_VERSION_1, &self,
            State::RegisterService, State::UnregisterService, State::Call, State::Subscribe, State::Unsubscribe, State::Publish};
        std::memcpy(out, &table, sizeof(table));
        return PULSE_OK;
    });
}

void MessagingAdapter::Close() noexcept {
    if (GetCurrentThreadId() != state_->thread || state_->closed) return;
    state_->closed = true;
    std::erase_if(State::Entries(), [&](const auto& pair) { return pair.second.session.lock() == state_; });
}

bool MessagingAdapter::CallbackActive() const noexcept {
    return GetCurrentThreadId() == state_->thread && state_->busy;
}

} // namespace pulse::extensions::native
