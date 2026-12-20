#include <pulse/archive.hpp>
#include "../../../extensions/7zip/archive_service.h"
#include "../../app/extensions/native/messaging_adapter.h"
#include <cstdio>

namespace {
using namespace pulse::extensions;
using namespace pulse::sdk;
using pulse::seven_zip::ArchiveService;
namespace wire = pulse::sdk::archive_protocol;

int failures = 0;
void Check(bool ok, const char* description) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", description);
    if (!ok) ++failures;
}

struct Peer {
    CallerBinding binding;
    native::MessagingAdapter adapter;
    PulseHostV1 host{sizeof(PulseHostV1), PULSE_ABI_VERSION_1, this, Query};
    PulseContextSelectionEntry entry{sizeof(PulseContextSelectionEntry), 0, View("C:\\Data\\Book.ZIP"), View("Book.ZIP")};
    PulseContextSelectionSnapshot selection{sizeof(PulseContextSelectionSnapshot), 1, View("C:\\Data"), &entry, 1};
    PulseStatus read_status = PULSE_OK;
    bool legacy = false;

    Peer(authorization::Registry& registry, const authorization::PackageIdentity& package, authorization::OwnerHandle owner)
        : binding(registry.CaptureBinding(package, owner).value()),
          adapter(binding, [this, &registry] { return registry.ValidateBinding(binding); }) {}

    static PulseStatus PULSE_CALL Query(void* context, PulseStringView name, uint32_t version, void* out, uint32_t size) {
        auto& self = *static_cast<Peer*>(context);
        const std::string_view service(name.data, name.length);
        if (service == PULSE_MESSAGING_INTERFACE_NAME) {
            if (self.legacy && version > 1) return PULSE_ERROR_ABI;
            return self.adapter.Query(version, out, size);
        }
        if (service != PULSE_CONTEXT_INTERFACE_NAME) return PULSE_ERROR_UNAVAILABLE;
        if (version != 1 || !out || size < sizeof(PulseContextV1)) return PULSE_ERROR_ABI;
        auto& table = *static_cast<PulseContextV1*>(out);
        table = {};
        table.size = sizeof(table);
        table.version = version;
        table.context = &self;
        table.get_selection = [](void* instance, PulseContextSelectionFn callback, void* user) -> PulseStatus {
            const auto& peer = *static_cast<Peer*>(instance);
            if (peer.read_status == PULSE_OK) callback(user, &peer.selection);
            return peer.read_status;
        };
        table.get = [](void* instance, PulseContextChangeFn callback, void* user) -> PulseStatus {
            const auto& peer = *static_cast<Peer*>(instance);
            PulseContextSnapshot info{};
            info.size = sizeof(info);
            info.directory = View("C:\\Data"); // FriendlyPathText removes the extended drive prefix.
            info.selection_revision = peer.selection.selection_revision;
            info.selection_count = peer.selection.entry_count;
            callback(user, &info);
            return PULSE_OK;
        };
        return PULSE_OK;
    }
};

void Run() {
    authorization::Registry registry;
    const authorization::PackageIdentity a{0, "example.actions", "1", 1};
    const authorization::PackageIdentity b{1, "pulse.7zip", "1", 1};
    const auto owner = registry.RegisterOwner(101).value();
    Check(registry.SyncPackages({{a,true}, {b,true}}), "register active packages");
    Peer caller(registry, a, owner), provider(registry, b, owner);
    provider.selection.selection_revision = 42;
    ArchiveService service;
    ArchiveClient client;
    Check(client.Open(caller.host) == PULSE_OK && !client.Available(), "cold provider unavailable");
    bool ready = true, fail_post = false, cold = false, fail_load = false;
    unsigned shows = 0;
    std::function<void()> deferred;
    ArchiveService::Lease form;
    const auto open = [&] {
        return service.Open(Host(provider.host), {".zip", ".7z"},
            [&](std::function<void()> fn) -> PulseStatus {
                if (cold) {
                    return service.AfterSettings([&, fn = std::move(fn)]() mutable { deferred = std::move(fn); },
                        [&] { if (fail_load) service.SettingsLoaded(false); });
                }
                deferred = std::move(fn);
                return fail_post ? PULSE_ERROR_STATE : PULSE_OK;
            },
            [&](ArchiveAction) { return ready; },
            [&](ArchiveService::Lease dialog) { form = std::move(dialog); ++shows; });
    };
    provider.legacy = true;
    Check(open() == PULSE_ERROR_UNAVAILABLE && !client.Available(), "no implicit messaging V1 fallback");
    provider.legacy = false;
    Check(open() == PULSE_OK && client.Available(), "discover service in current window");
    Messaging bus;
    std::string answer;
    Check(bus.Open(caller.host) == PULSE_OK &&
        bus.Call(wire::kPackage, wire::kService, "extract:C:\\other.zip", answer) == PULSE_ERROR_ARGUMENT &&
        !deferred, "messages cannot choose paths or undocumented actions");
    const auto send = [&](ArchiveAction action) -> PulseStatus {
        PulseStatus result = -1;
        const auto status = client.Request(action, Selection::Copy(caller.selection),
            [&](PulseStatus reply) { result = reply; });
        if (status != PULSE_OK) return status;
        caller.adapter.Poll();
        if (client.Pending()) client.Cancel();
        return result;
    };
    constexpr auto extract = ArchiveAction::ExtractTo;
    constexpr auto compress = ArchiveAction::Compress;
    ready = false;
    Check(send(extract) == PULSE_ERROR_STATE && !deferred, "unready settings block dispatch");
    ready = true;
    provider.read_status = PULSE_ERROR_PERMISSION;
    Check(send(extract) == PULSE_ERROR_PERMISSION && !deferred, "read denial is propagated");
    provider.read_status = PULSE_OK;
    provider.entry.name = View("Else.zip");
    Check(send(extract) == PULSE_ERROR_STATE && !deferred, "same count with a different item is stale");
    provider.entry.name = caller.entry.name;
    fail_post = true;
    Check(send(extract) == PULSE_ERROR_STATE, "failed dispatch returns failure");
    if (deferred) deferred();
    Check(shows == 0, "failed dispatch never opens UI");
    fail_post = false;
    Check(send(extract) == PULSE_OK && deferred && !shows, "independent revisions and explicit handoff");
    Check(send(compress) == PULSE_ERROR_STATE, "overlapping request refused");
    ++provider.selection.selection_revision;
    if (deferred) deferred();
    Check(!shows, "queued dialog refused after revision changes");
    Check(send(extract) == PULSE_OK, "retry with a retained completed dispatch slot");
    if (deferred) deferred();
    Check(shows == 1 && form && form->paths == std::vector<std::string>{"C:\\Data\\Book.ZIP"} &&
        form->request.action == extract && !form->folder, "extract-to uses host paths and case-insensitive suffix");
    Check(send(compress) == PULSE_ERROR_STATE, "open dialog blocks further requests");
    // The SDK dispatcher, worker or form can retain a copy after cancellation.
    const auto retained = form;
    Check(retained && retained->Finish() && !retained->Finish(), "close exactly once, even with retained callbacks");
    form.reset();
    Check(send(compress) == PULSE_OK, "cancel then retry while the old callback is still alive");
    ++provider.selection.selection_revision;
    if (deferred) deferred();
    Check(shows == 1 && !form, "retry still revalidates its own revision");
    provider.entry.name = caller.entry.name = View("Report.txt");
    provider.entry.path = caller.entry.path = View("C:\\Data\\Report.txt");
    Check(send(extract) == PULSE_ERROR_UNAVAILABLE, "extract-to rejects unsupported files");
    provider.entry.flags = caller.entry.flags = PULSE_CONTEXT_ENTRY_DIRECTORY;
    Check(send(extract) == PULSE_ERROR_ARGUMENT, "extract-to rejects folders");
    provider.entry.path = caller.entry.path = View("\\\\?\\C:\\Data\\Report.txt");
    provider.selection.directory = caller.selection.directory = View("\\\\?\\C:\\Data");
    Check(send(compress) == PULSE_OK, "extended drive path and friendly summary agree");
    if (deferred) deferred();
    Check(shows == 2 && form && form->folder && form->request.action == compress,
          "compression hands off host folder metadata");
    service.Close();
    Check(form && !form->active && !client.Available(), "stop revokes active dialog");
    form.reset();
    Check(open() == PULSE_OK && send(compress) == PULSE_OK, "restart accepts fresh request");
    service.Close();
    if (deferred) deferred();
    Check(shows == 2 && !form, "stop drops pending handoff");

    deferred = {};
    cold = true;
    fail_load = true;
    Check(open() == PULSE_OK && send(compress) == PULSE_ERROR_STATE && !deferred,
          "immediate settings failure frees the cold request");
    fail_load = false;
    Check(send(compress) == PULSE_OK && !deferred && send(compress) == PULSE_ERROR_STATE,
          "only one request can wait for settings");
    service.SettingsLoaded(false);
    service.SettingsLoaded(true);
    Check(!deferred && !form && shows == 2, "a failed load never replays on later refresh");
    Check(send(compress) == PULSE_OK && !deferred, "retry after failed settings load");
    ++provider.selection.selection_revision;
    service.SettingsLoaded(true);
    if (deferred) deferred();
    Check(deferred && !form && shows == 2, "cold handoff rechecks selection after loading settings");
    deferred = {};
    Check(send(compress) == PULSE_OK && !deferred, "fresh selection waits for settings");
    service.SettingsLoaded(true);
    if (deferred) deferred();
    deferred = {};
    service.SettingsLoaded(true);
    Check(!deferred && form && shows == 3, "only one dialog after repeated settings updates");
    if (form) form->Finish();
    form.reset();
    Check(send(compress) == PULSE_OK && !deferred, "another cold request can be queued");
    service.Close();
    service.SettingsLoaded(true);
    Check(!deferred && shows == 3 && !form, "stopping discards the waiting continuation");
}
} // namespace
int main() {
    Run();
    return failures ? 1 : 0;
}
