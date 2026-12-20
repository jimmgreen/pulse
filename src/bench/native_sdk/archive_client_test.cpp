#include <pulse/archive.hpp>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using pulse::sdk::ArchiveAction;
using pulse::sdk::ArchiveClient;
using pulse::sdk::Selection;
using pulse::sdk::View;
namespace wire = pulse::sdk::archive_protocol;

int failed = 0;
void Check(bool value, const char* label) {
    std::printf("[%s] %s\n", value ? "PASS" : "FAIL", label);
    if (!value) ++failed;
}

constexpr auto compress = ArchiveAction::Compress;
constexpr auto extract = ArchiveAction::ExtractTo;

struct Loaded {
    PulseContextSelectionEntry entry{sizeof(entry), 0, View("C:\\work\\book.zip"), View("book.zip")};
    PulseContextSelectionSnapshot snapshot{sizeof(snapshot), 137, View("C:\\work"), &entry, 1};
};

void Protocol() {
    Loaded caller, provider;
    provider.snapshot.selection_revision = 3;
    wire::Request parsed{};
    std::string payload;
    Check(wire::Encode(extract, caller.snapshot, payload) == PULSE_OK &&
          payload == "1:E:1:50573db3b0af0cea" && wire::Parse(payload, parsed) == PULSE_OK &&
          parsed.action == extract && parsed.count == 1 && wire::Match(parsed, provider.snapshot) == PULSE_OK,
          "fixed wire vector matches across independent attachment revisions");
    provider.entry.path = View("C:\\other\\book.zip");
    Check(wire::Match(parsed, provider.snapshot) == PULSE_ERROR_STATE, "same name with a different path is stale");
    provider.entry = caller.entry;
    provider.entry.name = View("other.zip");
    Check(wire::Match(parsed, provider.snapshot) == PULSE_ERROR_STATE, "same path with a different name is stale");
    provider.entry = caller.entry;
    provider.snapshot.directory = View("C:\\other");
    Check(wire::Match(parsed, provider.snapshot) == PULSE_ERROR_STATE, "different parent is stale");
    provider.snapshot.directory = caller.snapshot.directory;
    provider.snapshot.selection_revision = 0;
    Check(wire::Match(parsed, provider.snapshot) == PULSE_ERROR_STATE, "provider needs a live local revision");

    const std::vector<std::string> invalid{
        "", "1:E:1:", "2:E:1:0123456789abcdef", "1:Q:1:0123456789abcdef", "1:C:0:0123456789abcdef",
        "1:C:-2:0123456789abcdef", "1:C:01:0123456789abcdef", "1:C:4097:0123456789abcdef",
        "1:E:65:0123456789abcdef", "1:E:1:0123456789ABCDEF", "1:C:1:0123456789abcdeg",
        "1:C:1:0123456789abcdef\n", "1:C:1:0123456789abcdef:password", "1:E:1:C:\\other\\x.zip",
        payload + '\0', payload + " ", std::string(65536, 'x')};
    bool rejected = true;
    for (const auto& value : invalid) {
        if (wire::Parse(value, parsed) != PULSE_ERROR_ARGUMENT) rejected = false;
    }
    for (size_t i = 0; i < payload.size(); ++i) {
        auto broken = payload;
        broken[i] = '\0';
        if (wire::Parse(broken, parsed) != PULSE_ERROR_ARGUMENT) rejected = false;
    }
    Check(rejected && parsed.action == extract && parsed.count == 1,
          "reject unknown actions, noncanonical fields, embedded NULs, suffixes and oversized messages");

    caller.entry.flags = PULSE_CONTEXT_ENTRY_DIRECTORY;
    Check(wire::Encode(extract, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT &&
          wire::Encode(compress, caller.snapshot, payload) == PULSE_OK && wire::Parse(payload, parsed) == PULSE_OK &&
          parsed.action == compress, "folders can only request the compression dialog");
    caller.entry.flags = 0;
    Check(wire::Match(parsed, caller.snapshot) == PULSE_ERROR_STATE, "directory flag is part of the fingerprint");
    caller.entry.flags = 2;
    Check(wire::Encode(compress, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT, "unknown entry flags fail closed");
    caller.entry.flags = 0;
    --caller.entry.size;
    Check(wire::Encode(compress, caller.snapshot, payload) == PULSE_ERROR_ABI, "short selection entry");
    ++caller.entry.size;
    caller.snapshot.entries = nullptr;
    Check(wire::Encode(compress, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT, "missing selection array");
    std::vector<PulseContextSelectionEntry> entries(4097, caller.entry);
    caller.snapshot.entries = entries.data();
    caller.snapshot.entry_count = 4097;
    Check(wire::Encode(compress, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT, "compression limit");
    caller.snapshot.entry_count = 4096;
    Check(wire::Encode(compress, caller.snapshot, payload) == PULSE_OK && payload.size() == wire::kMaxPayloadBytes &&
          wire::Parse(payload, parsed) == PULSE_OK && parsed.count == 4096, "maximum compression request fits 25 bytes");
    caller.snapshot.entry_count = 65;
    Check(wire::Encode(extract, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT, "extraction limit");
    caller.snapshot.entry_count = 64;
    Check(wire::Encode(extract, caller.snapshot, payload) == PULSE_OK && wire::Parse(payload, parsed) == PULSE_OK &&
          parsed.count == 64, "maximum extraction request");
    const std::string large(65536, 'x');
    for (auto& row : entries) row.path = View(large);
    Check(wire::Encode(extract, caller.snapshot, payload) == PULSE_ERROR_ARGUMENT, "total UTF-8 budget includes names");
    caller.snapshot.entry_count = 2;
    entries[0] = caller.entry;
    entries[1].name = View("文件.zip");
    entries[1].path = View("C:\\work\\文件.zip");
    const bool valid = wire::Encode(compress, caller.snapshot, payload) == PULSE_OK &&
                       wire::Parse(payload, parsed) == PULSE_OK;
    std::swap(entries[0], entries[1]);
    Check(valid && wire::Match(parsed, caller.snapshot) == PULSE_ERROR_STATE, "ordered UTF-8 names and paths");
}

// Simulate a V2 host without any disk, GUI or application dependencies. Hold
// the queued bytes and complete on demand to exercise both sides of delivery.
struct FakeHost {
    Loaded loaded;
    PulseHostV1 host{sizeof(host), PULSE_ABI_VERSION_1, this, Query};
    uint32_t messaging_version = 2;
    bool selection_api = true, active = true, changed = false, loading = false;
    bool wrong_provider = false;
    PulseStatus selection_status = PULSE_OK;
    std::string payload;
    PulseMessageResultFn result = nullptr;
    void* result_user = nullptr;
    unsigned calls = 0, cancelled = 0;

    template<class... Args>
    static PulseStatus PULSE_CALL Unused(Args...) noexcept { return PULSE_ERROR_UNAVAILABLE; }

    static PulseStatus PULSE_CALL Query(void* user, PulseStringView name, uint32_t version,
                                        void* out, uint32_t size) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        const std::string_view id(name.data, name.length);
        if (id == PULSE_CONTEXT_INTERFACE_NAME && version == 1 && size == sizeof(PulseContextV1)) {
            *static_cast<PulseContextV1*>(out) = {sizeof(PulseContextV1), 1, &self, Summary, Unused, Unused,
                                                  self.selection_api ? Read : nullptr};
            return PULSE_OK;
        }
        if (id != PULSE_MESSAGING_INTERFACE_NAME || version > self.messaging_version)
            return PULSE_ERROR_UNAVAILABLE;
        const uint32_t length = version == 1 ? sizeof(PulseMessagingV1) : sizeof(PulseMessagingV2);
        if (size != length) return PULSE_ERROR_ABI;
        PulseMessagingV2 table{length, version, &self, Unused, Unused, Unused, Unused, Unused, Unused,
                               Discover, Queue, Cancel};
        std::memcpy(out, &table, length);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Read(void* user, PulseContextSelectionFn fn, void* data) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        if (self.selection_status != PULSE_OK) return self.selection_status;
        fn(data, &self.loaded.snapshot);
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Summary(void* user, PulseContextChangeFn fn, void* data) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        PulseContextSnapshot now{};
        now.size = sizeof(now);
        now.selection_revision = self.loaded.snapshot.selection_revision + (self.changed ? 1u : 0u);
        now.directory = self.loaded.snapshot.directory;
        now.selection_count = self.loaded.snapshot.entry_count;
        now.loading = self.loading ? 1u : 0u;
        fn(data, &now);
        return PULSE_OK;
    }
    static bool Target(PulseStringView package, PulseStringView service) noexcept {
        return package.data && service.data && std::string_view(package.data, package.length) == "pulse.7zip" &&
               std::string_view(service.data, service.length) == "pulse.archive.dialog.v1";
    }
    static PulseStatus PULSE_CALL Discover(void* user, PulseStringView package, PulseStringView service,
                                           PulseMessageDiscoverFn fn, void* data) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        if (!Target(package, service)) return PULSE_ERROR_ARGUMENT;
        if (!self.active) return PULSE_OK;
        PulseMessageServiceInfo info{sizeof(info), 0, self.wrong_provider ? View("other.provider") : package, service};
        return fn(data, &info);
    }
    static PulseStatus PULSE_CALL Queue(void* user, PulseStringView package, PulseStringView service,
                                        PulseStringView bytes, PulseMessageResultFn fn, void* data,
                                        PulseMessageRequest* request) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        if (!Target(package, service)) return PULSE_ERROR_ARGUMENT;
        if (!self.active || self.result) return PULSE_ERROR_UNAVAILABLE;
        try { self.payload.assign(bytes.data, bytes.length); }
        catch (...) { return PULSE_ERROR_STATE; }
        self.result = fn;
        self.result_user = data;
        *request = ++self.calls;
        return PULSE_OK;
    }
    static PulseStatus PULSE_CALL Cancel(void* user, PulseMessageRequest request) noexcept {
        auto& self = *static_cast<FakeHost*>(user);
        if (!self.result || request != self.calls) return PULSE_ERROR_STATE;
        self.result = nullptr;
        self.result_user = nullptr;
        ++self.cancelled;
        return PULSE_OK;
    }
    void Complete(PulseStatus status, std::string_view reply = {}) {
        const auto fn = std::exchange(result, nullptr);
        if (fn) fn(std::exchange(result_user, nullptr), calls, status, View(reply));
    }
};

void Client() {
    FakeHost host;
    ArchiveClient client;
    auto selection = Selection::Copy(host.loaded.snapshot);
    int completions = 0;
    PulseStatus result = -1;
    const auto done = [&](PulseStatus status) { ++completions; result = status; };
    host.messaging_version = 0;
    Check(client.Open(host.host) == PULSE_ERROR_UNAVAILABLE && !client.Available(), "missing messaging");
    host.messaging_version = 1;
    Check(client.Open(host.host) == PULSE_ERROR_UNAVAILABLE &&
          client.Request(compress, selection, done) == PULSE_ERROR_UNAVAILABLE, "no synchronous V1 fallback");
    host.messaging_version = 2;
    host.selection_api = false;
    Check(client.Open(host.host) == PULSE_ERROR_UNAVAILABLE && !client.Available(), "old context without selection");
    host.selection_api = true;
    host.active = false;
    Check(client.Open(pulse::sdk::Host(host.host)) == PULSE_OK && !client.Available() &&
          client.Request(extract, selection, done) == PULSE_ERROR_UNAVAILABLE, "inactive provider is optional");
    host.active = true;
    host.wrong_provider = true;
    Check(!client.Available(), "discovery rejects a different package");
    host.wrong_provider = false;
    Check(client.Available(), "exact provider and service become available");
    Check(client.Request(compress, {}, done) == PULSE_ERROR_ARGUMENT &&
          client.Request(extract, selection, {}) == PULSE_ERROR_ARGUMENT &&
          client.Request(static_cast<ArchiveAction>(123), selection, done) == PULSE_ERROR_ARGUMENT,
          "empty selection, missing handler and unknown action");
    --selection.revision;
    Check(client.Request(extract, selection, done) == PULSE_ERROR_STATE, "caller revision mismatch");
    selection.revision = 0;
    selection.items[0].path = "C:\\other\\book.zip";
    Check(client.Request(compress, selection, done) == PULSE_ERROR_STATE, "frozen menu cannot supply a different path");
    selection = Selection::Copy(host.loaded.snapshot);
    host.changed = true;
    Check(client.Request(extract, selection, done) == PULSE_ERROR_STATE, "revision changed between local reads");
    host.changed = false;
    host.loading = true;
    Check(client.Request(compress, selection, done) == PULSE_ERROR_STATE, "loading before dispatch");
    host.loading = false;
    host.selection_status = PULSE_ERROR_PERMISSION;
    Check(client.Request(compress, selection, done) == PULSE_ERROR_PERMISSION && !host.calls && !completions,
          "local failures never enqueue or call the handler");
    host.selection_status = PULSE_OK;
    selection.revision = 0;
    Check(client.Request(extract, selection, done) == PULSE_OK && client.Pending() && !completions &&
          host.payload == "1:E:1:50573db3b0af0cea" && client.Request(compress, selection, done) == PULSE_ERROR_STATE &&
          client.Open(host.host) == PULSE_ERROR_STATE, "bind exact frozen selection and retain just one async request");
    Loaded provider;
    provider.snapshot.selection_revision = 7;
    wire::Request parsed{};
    const bool accepted = wire::Parse(host.payload, parsed) == PULSE_OK &&
                          wire::Match(parsed, provider.snapshot) == PULSE_OK;
    host.Complete(accepted ? PULSE_OK : PULSE_ERROR_STATE, wire::kAccepted);
    Check(!client.Pending() && completions == 1 && result == PULSE_OK, "independent provider accepts dialog handoff");
    const auto queued = client.Request(compress, selection, done);
    provider.entry.name = View("replacement.zip");
    const auto status = wire::Parse(host.payload, parsed) == PULSE_OK
        ? wire::Match(parsed, provider.snapshot) : PULSE_ERROR_ARGUMENT;
    host.Complete(status);
    Check(queued == PULSE_OK && parsed.action == compress && completions == 2 && result == PULSE_ERROR_STATE,
          "selection replacement while queued fails at provider");
    const auto malformed = client.Request(compress, selection, done);
    host.Complete(PULSE_OK, "accepted:extra");
    Check(malformed == PULSE_OK && completions == 3 && result == PULSE_ERROR_ABI, "reject unexpected success reply");
    const auto revoked = client.Request(extract, selection, done);
    host.Complete(PULSE_ERROR_UNAVAILABLE);
    Check(revoked == PULSE_OK && completions == 4 && result == PULSE_ERROR_UNAVAILABLE, "provider revoked after queue");
    Check(client.Request(compress, selection, done) == PULSE_OK && client.Cancel() == PULSE_OK &&
          client.Cancel() == PULSE_OK && !client.Pending() && !host.result && host.cancelled == 1, "idempotent cancel");
    {
        ArchiveClient temporary;
        Check(temporary.Open(host.host) == PULSE_OK && temporary.Request(extract, selection, done) == PULSE_OK,
              "request retained by client");
    }
    host.Complete(PULSE_OK, wire::kAccepted);
    Check(!host.result && host.cancelled == 2 && completions == 4, "destruction cancels and suppresses completion");
}
} // namespace

int main() {
    Protocol();
    Client();
    return failed ? 1 : 0;
}
