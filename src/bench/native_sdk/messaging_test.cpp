#include <pulse/messaging.hpp>
#include "../../app/extensions/native/crash_guard.h"
#include "../../app/extensions/native/messaging_adapter.h"
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace pulse::extensions;
using native::MessagingAdapter;
using pulse::sdk::Message;
using pulse::sdk::MessageRegistration;
using pulse::sdk::MessageRequest;
using pulse::sdk::MessageServiceInfo;
using pulse::sdk::Messaging;
using pulse::sdk::View;

int failed = 0;
void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    if (!value) ++failed;
}

bool Attributed(std::string_view package) {
    const char* active = native::crash_guard::ActiveCallPackage();
    return active && active == package;
}

struct Fixture {
    authorization::Registry registry;
    authorization::PackageIdentity a{0, "example.a", "1", 1};
    authorization::PackageIdentity b{1, "example.b", "1", 1};
    authorization::PackageIdentity c{2, "example.c", "1", 1};
    authorization::OwnerHandle owner = registry.RegisterOwner(101).value();
    authorization::OwnerHandle other = registry.RegisterOwner(202).value();
    Fixture() {
        if (!registry.SyncPackages({{a, true}, {b, true}, {c, true}})) throw std::runtime_error("registry setup");
    }
};

struct Peer {
    CallerBinding caller;
    bool active = true;
    unsigned wakes = 0;
    bool eager_poll = false;
    MessagingAdapter adapter;
    PulseMessagingV1 api{};
    PulseMessagingV2 v2{};
    Messaging bus;

    static PulseStatus PULSE_CALL Query(void* context, PulseStringView name, uint32_t version, void* out, uint32_t size) {
        if (std::string_view(name.data, name.length) != PULSE_MESSAGING_INTERFACE_NAME) return PULSE_ERROR_UNAVAILABLE;
        return static_cast<MessagingAdapter*>(context)->Query(version, out, size);
    }
    static PulseStatus PULSE_CALL LegacyQuery(void* context, PulseStringView name, uint32_t version, void* out, uint32_t size) {
        return version == 1 ? Query(context, name, version, out, size) : PULSE_ERROR_ABI;
    }
    Peer(Fixture& f, const authorization::PackageIdentity& package, authorization::OwnerHandle owner)
        : caller(f.registry.CaptureBinding(package, owner).value()),
          adapter(caller, [this, &f] { return f.registry.ValidateBinding(caller); }, [this] { return active; },
                  [this] { ++wakes; if (eager_poll) adapter.Poll(); }) {
        const PulseHostV1 host{sizeof(PulseHostV1), PULSE_ABI_VERSION_1, &adapter, Query};
        if (adapter.Query(1, &api, sizeof(api)) != PULSE_OK || adapter.Query(2, &v2, sizeof(v2)) != PULSE_OK ||
            bus.Open(host) != PULSE_OK)
            throw std::runtime_error("query messaging");
    }
};

PulseStatus Echo(const Message& message, std::string& result) {
    result = message.payload;
    return PULSE_OK;
}

void Services() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner), c(f, f.c, f.owner), other(f, f.b, f.other);
    MessageRegistration service, duplicate, unrelated;
    std::string reply = "unchanged";
    Check(a.adapter.Query(3, &a.api, sizeof(a.api)) == PULSE_ERROR_ABI &&
          a.adapter.Query(2, &a.api, sizeof(a.api)) == PULSE_ERROR_ARGUMENT &&
          a.adapter.Query(1, &a.api, sizeof(a.api) - 1) == PULSE_ERROR_ARGUMENT &&
          a.adapter.Query(1, nullptr, sizeof(a.api)) == PULSE_ERROR_ARGUMENT, "query checks version, size and pointer");
    Check(other.bus.RegisterService("echo", Echo, unrelated) == PULSE_OK &&
          a.bus.Call("example.b", "echo", "x", reply) == PULSE_ERROR_UNAVAILABLE && reply == "unchanged",
          "another window's registered service is invisible");
    b.active = false;
    bool observed = false;
    Check(b.bus.RegisterService("echo", [&](const Message& request, std::string& result) -> PulseStatus {
        std::string nested;
        observed = request.sender_package == "example.a" && request.name == "echo" && request.payload == "测试" &&
            Attributed("example.b") && a.adapter.CallbackActive() && b.adapter.CallbackActive() &&
            b.bus.Call("example.a", "back", "", nested) == PULSE_ERROR_STATE &&
            c.bus.Publish("test", "") == PULSE_ERROR_STATE;
        return Echo(request, result);
    }, service) == PULSE_OK && a.bus.Call({}, "echo", "x", reply) == PULSE_ERROR_UNAVAILABLE &&
        b.bus.Publish("test", "") == PULSE_ERROR_STATE, "activation can register, but cannot send or receive yet");
    b.active = true;
    Check(a.bus.Call({}, "echo", "测试", reply) == PULSE_OK && reply == "测试" && observed &&
          !a.adapter.CallbackActive() && !b.adapter.CallbackActive() && !native::crash_guard::ActiveCallPackage(),
          "unique service, trusted sender, UTF-8 response, both unload gates and nested dispatch rejection");
    Check(b.bus.RegisterService("echo", Echo, duplicate) == PULSE_ERROR_STATE && !duplicate &&
          b.bus.Call("example.b", "echo", "", reply) == PULSE_ERROR_UNAVAILABLE &&
          c.bus.RegisterService("echo", Echo, duplicate) == PULSE_OK &&
          a.bus.Call({}, "echo", "", reply) == PULSE_ERROR_UNAVAILABLE &&
          a.bus.Call("example.c", "echo", "selected", reply) == PULSE_OK && reply == "selected",
          "reject duplicates within a package, loopback and ambiguous routing, allow explicit target");
    auto moved = std::move(duplicate);
    moved.Reset();
    Check(!duplicate && !moved && a.bus.Call("example.c", "echo", "", reply) == PULSE_ERROR_UNAVAILABLE,
          "move-only registration releases the selected endpoint once");
    PulseStatus worker_call = PULSE_OK, worker_query = PULSE_OK;
    std::thread worker([&] {
        PulseMessagingV1 table{};
        worker_query = a.adapter.Query(1, &table, sizeof(table));
        worker_call = a.bus.Call({}, "echo", "test", reply);
    });
    worker.join();
    Check(worker_call == PULSE_ERROR_STATE && worker_query == PULSE_ERROR_STATE, "reject access off the owner thread");
    Check(f.registry.SyncPackages({{f.a, true}, {f.b, false}, {f.c, true}}) &&
          a.bus.Call({}, "echo", "", reply) == PULSE_ERROR_UNAVAILABLE &&
          b.bus.Publish("test", "") == PULSE_ERROR_STATE, "disabled package loses both directions immediately");
    const auto replacement = f.registry.RegisterOwner(f.owner.key).value();
    Peer new_b(f, f.c, replacement);
    Check(new_b.bus.RegisterService("echo", Echo, duplicate) == PULSE_OK &&
          a.bus.Call("example.c", "echo", "", reply) == PULSE_ERROR_STATE, "reused window key invalidates prior incarnation");
    duplicate.Reset();
}

void Events() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner), c(f, f.c, f.owner), other(f, f.b, f.other);
    MessageRegistration first, later, fresh, wildcard, foreign, self;
    std::string order;
    bool inside = false;
    auto record = [&](const Message&) { order += 'X'; };
    Check(b.bus.Subscribe("changed", [&](const Message& message) {
        order += 'B';
        inside = Attributed("example.b") && a.adapter.CallbackActive() && b.adapter.CallbackActive() &&
            message.name == "changed" && message.payload == "data" && message.sender_package == "example.a" &&
            b.bus.Publish("changed", "") == PULSE_ERROR_STATE;
        first.Reset();
        later.Reset();
        inside = inside && b.bus.Subscribe("changed", [&](const Message&) { order += 'N'; }, fresh, "example.a") == PULSE_OK;
    }, first, "example.a") == PULSE_OK && b.bus.Subscribe("changed", record, later, "example.a") == PULSE_OK &&
          c.bus.Subscribe("changed", [&](const Message&) { order += 'C'; }, wildcard) == PULSE_OK &&
          other.bus.Subscribe("changed", record, foreign) == PULSE_OK && a.bus.Subscribe("changed", record, self) == PULSE_OK,
          "register exact and wildcard subscriptions");
    uint32_t count = 99;
    Check(a.bus.Publish("changed", "data", {}, &count) == PULSE_OK && count == 2 && inside && order == "BC",
          "ordered fanout skips self, other owners, removed and newly created subscriptions");
    Check(c.bus.Publish("changed", "data", "example.b", &count) == PULSE_OK && !count &&
          a.bus.Publish("other", "data", {}, &count) == PULSE_OK && !count &&
          a.bus.Publish("changed", "data", "example.b", &count) == PULSE_OK && count == 1 && order == "BCN",
          "sender and target filters, topic isolation and no listeners");
    b.adapter.Close();
    Check(a.bus.Publish("changed", "data", {}, &count) == PULSE_OK && count == 1 && order == "BCNC" &&
          b.bus.Publish("changed", "data") == PULSE_ERROR_STATE, "close removes all subscriptions and rejects stale tables");
    MessageRegistration stop, tail;
    bool held = false;
    c.bus.Subscribe("stop", [&](const Message&) {
        a.adapter.Close();
        held = c.adapter.CallbackActive() && a.adapter.CallbackActive();
    }, stop);
    c.bus.Subscribe("stop", record, tail);
    Check(a.bus.Publish("stop", "", {}, &count) == PULSE_ERROR_STATE && held && count == 1 && order == "BCNC" &&
          !a.adapter.CallbackActive() && !c.adapter.CallbackActive(), "closing sender during delivery suppresses later callbacks");
}

PulseStatus PULSE_CALL BadService(void*, const PulseMessage* message, PulseMessageReplyFn write, void* context) {
    const std::string_view mode(message->payload.data, message->payload.length);
    if (mode == "throw") throw std::runtime_error("provider");
    if (mode == "reject") return PULSE_ERROR_PERMISSION;
    if (mode == "invalid") write(context, View("\xff"));
    if (mode == "huge") write(context, {"x", PULSE_MESSAGING_MAX_PAYLOAD_BYTES + 1});
    if (mode == "twice") { write(context, View("once")); write(context, View("again")); }
    return PULSE_OK;
}

void LimitsAndFailures() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner);
    MessageRegistration service;
    std::string result;
    const std::string limit(PULSE_MESSAGING_MAX_PAYLOAD_BYTES, 'q');
    const std::string name(PULSE_MESSAGING_MAX_NAME_BYTES, 'n');
    Check(b.bus.RegisterService(name, Echo, service) == PULSE_OK && a.bus.Call({}, name, limit, result) == PULSE_OK &&
          result == limit && a.bus.Call({}, name, limit + "q", result) == PULSE_ERROR_ARGUMENT &&
          a.bus.Call({}, name, {}, result) == PULSE_OK && result.empty(), "payload and service length boundaries, empty reply");
    uint32_t count = 12;
    Check(a.api.publish(a.api.context, {}, View("test"), {nullptr, 1}, &count) == PULSE_ERROR_ARGUMENT && !count &&
          a.bus.Publish("bad name", "text") == PULSE_ERROR_ARGUMENT &&
          a.bus.Publish(name + "a", "") == PULSE_ERROR_ARGUMENT && a.bus.Publish("test", "", "bad/target") == PULSE_ERROR_ARGUMENT &&
          a.bus.Publish("test", "\xff") == PULSE_ERROR_ARGUMENT &&
          a.bus.Publish("test", std::string_view("a\0b", 3)) == PULSE_ERROR_ARGUMENT &&
          a.api.call(a.api.context, {}, View("test"), {}, nullptr, nullptr) == PULSE_ERROR_ARGUMENT,
          "reject null data, malformed UTF-8, embedded NUL, invalid names, targets and absent reply callback");
    uint64_t raw = 0;
    Check(b.api.register_service(b.api.context, View("bad"), BadService, nullptr, &raw) == PULSE_OK && raw &&
          a.api.unregister_service(a.api.context, raw) == PULSE_ERROR_ARGUMENT &&
          b.api.unsubscribe(b.api.context, raw) == PULSE_ERROR_ARGUMENT, "tokens are scoped to session and registration kind");
    result = "unchanged";
    Check(a.bus.Call({}, "bad", "none", result) == PULSE_ERROR_STATE &&
          a.bus.Call({}, "bad", "twice", result) == PULSE_ERROR_STATE &&
          a.bus.Call({}, "bad", "invalid", result) == PULSE_ERROR_ARGUMENT &&
          a.bus.Call({}, "bad", "huge", result) == PULSE_ERROR_ARGUMENT &&
          a.bus.Call({}, "bad", "reject", result) == PULSE_ERROR_PERMISSION &&
          a.bus.Call({}, "bad", "throw", result) == PULSE_ERROR_STATE && result == "unchanged" &&
          !b.adapter.CallbackActive() && !a.adapter.CallbackActive() && !native::crash_guard::ActiveCallPackage(),
          "missing, duplicate and invalid replies, provider failure and exception release both gates");
    Check(b.api.unregister_service(b.api.context, raw) == PULSE_OK &&
          b.api.unregister_service(b.api.context, raw) == PULSE_ERROR_ARGUMENT, "explicit unregister is single-use");
    service.Reset();
    {
        std::vector<MessageRegistration> services(PULSE_MESSAGING_MAX_SERVICES), events(PULSE_MESSAGING_MAX_SUBSCRIPTIONS);
        const auto ignore = [](const Message&) {};
        bool ok = true;
        for (size_t i = 0; i < services.size(); ++i)
            ok = ok && b.bus.RegisterService("svc." + std::to_string(i), Echo, services[i]) == PULSE_OK;
        for (auto& subscription : events) ok = ok && b.bus.Subscribe("event", ignore, subscription) == PULSE_OK;
        Check(ok && b.bus.RegisterService("overflow", Echo, service) == PULSE_ERROR_UNAVAILABLE &&
              b.bus.Subscribe("event", ignore, service) == PULSE_ERROR_UNAVAILABLE && !service, "independent per-session quotas");
    }
    bool held = false;
    Check(b.bus.RegisterService("stop", [&](const Message&, std::string& reply) -> PulseStatus {
        b.adapter.Close();
        held = b.adapter.CallbackActive() && a.adapter.CallbackActive();
        reply = "discard";
        return PULSE_OK;
    }, service) == PULSE_OK && a.bus.Call({}, "stop", "", result) == PULSE_ERROR_STATE && held &&
          result == "unchanged" && a.bus.Call({}, "stop", "", result) == PULSE_ERROR_UNAVAILABLE &&
          !a.adapter.CallbackActive() && !b.adapter.CallbackActive(), "closing provider mid-call suppresses reply and removes service");
}
void Discovery() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner), c(f, f.c, f.owner), other(f, f.b, f.other);
    MessageRegistration first, second, rival, self, foreign;
    Check(a.bus.SupportsV2() && a.api.version == 1 && a.api.size == sizeof(a.api) &&
          a.v2.version == 2 && a.v2.size == sizeof(a.v2) && a.api.context == a.v2.context &&
          a.api.publish == a.v2.publish && a.api.call == a.v2.call &&
          b.bus.RegisterService("echo", Echo, first) == PULSE_OK &&
          b.bus.RegisterService("extra", Echo, second) == PULSE_OK &&
          c.bus.RegisterService("echo", Echo, rival) == PULSE_OK &&
          a.bus.RegisterService("self", Echo, self) == PULSE_OK &&
          other.bus.RegisterService("foreign", Echo, foreign) == PULSE_OK, "V1 prefix and V2 registrations coexist");
    std::vector<MessageServiceInfo> list;
    Check(a.bus.Discover(list) == PULSE_OK && list.size() == 3 && list[0].package_id == "example.b" &&
          list[0].name == "echo" && list[1].name == "extra" && list[2].package_id == "example.c" &&
          a.bus.Discover(list, "example.b") == PULSE_OK && list.size() == 2 &&
          a.bus.Discover(list, {}, "echo") == PULSE_OK && list.size() == 2 &&
          a.bus.Discover(list, "example.c", "echo") == PULSE_OK && list.size() == 1 &&
          a.bus.Discover(list, "bad filter") == PULSE_ERROR_ARGUMENT && list.size() == 1 &&
          a.bus.Discover(list, {}, "unknown") == PULSE_OK && list.empty(), "discovery excludes self and foreign owners, filters exactly");
    const auto stop = [](void* user, const PulseMessageServiceInfo*) -> PulseStatus {
        auto& caller = *static_cast<Peer*>(user);
        std::vector<MessageServiceInfo> nested;
        return Attributed("example.a") && caller.adapter.CallbackActive() &&
            caller.bus.Discover(nested) == PULSE_ERROR_STATE ? PULSE_ERROR_PERMISSION : PULSE_OK;
    };
    Check(a.v2.discover(a.v2.context, {}, {}, stop, &a) == PULSE_ERROR_PERMISSION &&
          !a.adapter.CallbackActive() && !native::crash_guard::ActiveCallPackage(), "discovery may stop early and cannot reenter");
    MessageRequest request;
    const auto ignore = [](PulseStatus, std::string_view) {};
    Check(a.bus.CallAsync({}, "echo", "", ignore, request) == PULSE_ERROR_UNAVAILABLE &&
          a.bus.CallAsync("example.a", "self", "", ignore, request) == PULSE_ERROR_UNAVAILABLE &&
          a.bus.CallAsync({}, "foreign", "", ignore, request) == PULSE_ERROR_UNAVAILABLE &&
          a.bus.CallAsync({}, "extra", "\xff", ignore, request) == PULSE_ERROR_ARGUMENT &&
          !request.Pending() && !a.adapter.Pending() && !a.wakes, "bad, ambiguous, foreign and self requests never queue");
    c.active = false;
    Check(a.bus.Discover(list, {}, "echo") == PULSE_OK && list.size() == 1 && list[0].package_id == "example.b" &&
          c.bus.Discover(list) == PULSE_ERROR_STATE &&
          c.bus.CallAsync({}, "extra", "", ignore, request) == PULSE_ERROR_STATE, "inactive sender and provider excluded");
    Messaging legacy;
    std::string reply;
    const PulseHostV1 old{sizeof(PulseHostV1), PULSE_ABI_VERSION_1, &a.adapter, Peer::LegacyQuery};
    Check(legacy.Open(old) == PULSE_OK && !legacy.SupportsV2() && legacy.Call({}, "echo", "legacy", reply) == PULSE_OK &&
          reply == "legacy" && legacy.Discover(list) == PULSE_ERROR_UNAVAILABLE &&
          legacy.CallAsync({}, "echo", "", ignore, request) == PULSE_ERROR_UNAVAILABLE, "old hosts retain V1 without faking asynchronous delivery");
}

void Deferred() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner);
    MessageRegistration service, trigger;
    MessageRequest request, second;
    std::string log, payload = "first";
    bool guards = true;
    const auto record = [&](PulseStatus status, std::string_view reply) {
        guards = guards && status == PULSE_OK && Attributed("example.a") && a.adapter.CallbackActive() &&
            !b.adapter.CallbackActive() && a.bus.Publish("nested", "") == PULSE_ERROR_STATE;
        log += "<";
        log += reply;
        a.adapter.Poll();
    };
    Check(b.bus.RegisterService("echo", [&](const Message& input, std::string& output) {
        guards = guards && input.sender_package == "example.a" && Attributed("example.b") &&
            a.adapter.CallbackActive() && b.adapter.CallbackActive();
        log += ">";
        log += input.payload;
        a.adapter.Poll();
        return Echo(input, output);
    }, service) == PULSE_OK, "deferred requests use existing service handlers");
    a.eager_poll = true;
    Check(a.bus.CallAsync({}, "echo", payload, [&](PulseStatus status, std::string_view reply) {
        record(status, reply);
        guards = guards && !request.Pending() && a.bus.CallAsync({}, "echo", "third", record, request) == PULSE_OK;
    }, request) == PULSE_OK && request.Pending() && a.adapter.Pending() && a.wakes && log.empty() &&
          a.bus.CallAsync({}, "echo", "", record, request) == PULSE_ERROR_STATE &&
          a.bus.CallAsync("example.b", "echo", "second", record, second) == PULSE_OK && log.empty(),
          "submission wakes the host without inline delivery, duplicate pending handle is rejected");
    payload = "changed";
    PulseStatus wrong_cancel = PULSE_OK;
    std::thread worker([&] { a.adapter.Poll(); wrong_cancel = request.Cancel(); });
    worker.join();
    Check(wrong_cancel == PULSE_ERROR_STATE && request.Pending() && log.empty(), "worker cannot poll or detach a pending result");
    a.adapter.Poll();
    Check(guards && log == ">first<first" && a.adapter.Pending() && request.Pending() && second.Pending(),
          "one copied request per turn, unload gates and safe handle reuse from result");
    a.adapter.Poll();
    a.adapter.Poll();
    Check(guards && log == ">first<first>second<second>third<third" && !request.Pending() &&
          !second.Pending() && !a.adapter.Pending() && !a.adapter.CallbackActive() && !b.adapter.CallbackActive(),
          "FIFO across callback submissions, no recursive provider or result dispatch");
    log.clear();
    a.bus.Subscribe("trigger", [&](const Message&) {
        guards = guards && a.bus.CallAsync({}, "echo", "later", record, request) == PULSE_OK;
        a.adapter.Poll();
    }, trigger);
    Check(b.bus.Publish("trigger", "") == PULSE_OK && request.Pending() && log.empty(), "nested pump during synchronous notification cannot deliver queued calls");
    a.adapter.Poll();
    Check(guards && log == ">later<later" && !request.Pending(), "queued calls survive a blocked nested pump");
}

void Cancellation() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner);
    MessageRegistration service;
    MessageRequest request;
    unsigned invoked = 0, results = 0;
    bool cancelled = false;
    const auto record = [&](PulseStatus, std::string_view) { ++results; };
    b.bus.RegisterService("echo", [&](const Message& input, std::string& reply) {
        ++invoked;
        if (input.payload == "cancel") cancelled = request.Cancel() == PULSE_OK;
        return Echo(input, reply);
    }, service);
    const auto raw = [](void* user, PulseMessageRequest, PulseStatus, PulseStringView) { ++*static_cast<unsigned*>(user); };
    PulseMessageRequest id = 0;
    Check(a.v2.call_async(a.v2.context, {}, View("echo"), {}, raw, &results, &id) == PULSE_OK && id &&
          b.v2.cancel(b.v2.context, id) == PULSE_ERROR_ARGUMENT && a.v2.cancel(a.v2.context, id) == PULSE_OK &&
          a.v2.cancel(a.v2.context, id) == PULSE_ERROR_ARGUMENT && !a.adapter.Pending(), "only the submitting session can cancel a request once");
    {
        std::vector<MessageRequest> batch(PULSE_MESSAGING_MAX_PENDING);
        bool ok = true;
        for (auto& handle : batch) ok = ok && a.bus.CallAsync({}, "echo", "", record, handle) == PULSE_OK;
        auto moved = std::move(batch.back());
        Check(ok && moved.Pending() && !batch.back().Pending() &&
              a.bus.CallAsync({}, "echo", "", record, request) == PULSE_ERROR_UNAVAILABLE &&
              moved.Cancel() == PULSE_OK && a.bus.CallAsync({}, "echo", "", record, batch.back()) == PULSE_OK,
              "queue limit, move ownership, cancellation immediately frees capacity");
    }
    a.adapter.Poll();
    Check(!a.adapter.Pending() && !invoked && !results, "destroyed request handles remove queued calls");
    a.bus.CallAsync({}, "echo", "cancel", record, request);
    a.adapter.Poll();
    Check(cancelled && invoked == 1 && !results && !request.Pending(), "cancelling a running call suppresses its result");
    a.bus.CallAsync({}, "echo", "", record, request);
    a.adapter.Close();
    a.adapter.Poll();
    Check(!a.adapter.Pending() && invoked == 1 && !results, "sender stop drops pending work without entering either DLL");
}

void StaleRequests() {
    Fixture f;
    Peer a(f, f.a, f.owner), b(f, f.b, f.owner);
    MessageRegistration service;
    MessageRequest request;
    unsigned invoked = 0;
    std::vector<PulseStatus> statuses;
    const auto record = [&](PulseStatus status, std::string_view reply) {
        statuses.push_back(reply.empty() ? status : PULSE_OK);
    };
    const auto run = [&](const Message& input, std::string& reply) {
        ++invoked;
        return Echo(input, reply);
    };
    b.bus.RegisterService("echo", run, service);
    a.bus.CallAsync({}, "echo", "old", record, request);
    service.Reset();
    b.bus.RegisterService("echo", run, service);
    a.adapter.Poll();
    a.bus.CallAsync({}, "echo", "inactive", record, request);
    b.active = false;
    a.adapter.Poll();
    b.active = true;
    Check(!invoked && statuses == std::vector<PulseStatus>{PULSE_ERROR_UNAVAILABLE, PULSE_ERROR_UNAVAILABLE},
          "queued calls never follow replacement registrations or reach inactive providers");
    uint64_t bad = 0;
    b.api.register_service(b.api.context, View("bad"), BadService, nullptr, &bad);
    for (const auto mode : {"reject", "invalid", "throw"}) {
        a.bus.CallAsync({}, "bad", mode, record, request);
        a.adapter.Poll();
    }
    Check(statuses.size() == 5 && statuses[2] == PULSE_ERROR_PERMISSION && statuses[3] == PULSE_ERROR_ARGUMENT &&
          statuses[4] == PULSE_ERROR_STATE && !a.adapter.CallbackActive() && !b.adapter.CallbackActive(),
          "provider error, malformed reply and exception complete asynchronously once with empty data");
    a.bus.CallAsync({}, "echo", "closed", record, request);
    b.adapter.Close();
    a.adapter.Poll();
    Check(!invoked && statuses.size() == 6 && statuses.back() == PULSE_ERROR_UNAVAILABLE && !request.Pending(),
          "stopped provider produces a single unavailable result");
}
} // namespace

int main() {
    Services();
    Events();
    LimitsAndFailures();
    Discovery();
    Deferred();
    Cancellation();
    StaleRequests();
    return failed ? 1 : 0;
}
