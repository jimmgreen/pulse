#include "../app/extensions/store/installed_store.h"
#include "../app/extensions/store/install_transaction.h"
#include "../app/extensions/package_signature.h"
#include "../app/extensions/resource_settings.h"
#include "extension_package_fixture.h"
#include <condition_variable>
#include <iostream>
#include <mutex>

namespace fs = std::filesystem;
using namespace pulse::extensions::store;
using namespace package_fixture;
namespace {
int passed = 0, failed = 0;
void Check(bool ok, const char* text, const std::string& error = {}) {
    std::cout << (ok ? "[PASS] " : "[FAIL] ") << text;
    if (!ok) std::cout << " : " << error;
    std::cout << '\n'; ok ? ++passed : ++failed;
}
void Write(const fs::path& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary); out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) throw std::runtime_error("fixture write failed");
}
std::string Read(const fs::path& path) { std::ifstream in(path, std::ios::binary); return {std::istreambuf_iterator<char>(in), {}}; }
VerifiedPackage Package(const Key& key, int count, const std::string& name) {
    Fixture fixture(key, count, Pe(), "test.archive", name); VerifiedPackage out; std::string error;
    if (!Verify(fixture, out, error)) throw std::runtime_error(error); return out;
}
VerifiedPackage VersionedPackage(const Key& key, const std::string& name, const std::string& version) {
    Fixture fixture(key, 1, Pe(), "test.archive", name, version); VerifiedPackage out; std::string error;
    if (!Verify(fixture, out, error)) throw std::runtime_error(error); return out;
}
VerifiedPackage CustomPackage(const Key& key, int count, std::string dll, const std::string& id, const std::string& name) {
    Fixture fixture(key, count, std::move(dll), id, name); VerifiedPackage out; std::string error;
    if (!Verify(fixture, out, error)) throw std::runtime_error(error); return out;
}
void Install(const fs::path& root, const VerifiedPackage& package) {
    InstallReview review; InstallResult result; std::string error; std::atomic<bool> cancel = false;
    if (!ReviewInstall(root, package, review, error) || !CommitInstall(root, package, review, {true,true,true,false}, cancel, result, error)) throw std::runtime_error(error);
}
struct Gate {
    std::mutex mutex; std::condition_variable cv; bool entered = false, released = false;
    void Enter() { std::unique_lock lock(mutex); entered = true; cv.notify_all(); cv.wait(lock, [&] { return released; }); }
    bool Wait() { std::unique_lock lock(mutex); return cv.wait_for(lock, std::chrono::seconds(10), [&] { return entered; }); }
    void Release() { std::lock_guard lock(mutex); released = true; cv.notify_all(); }
};
}
int wmain() {
    std::cout << std::unitbuf;
    try {
        wchar_t module[32768]{}; GetModuleFileNameW(nullptr, module, 32768);
        const auto base = fs::path(module).parent_path() / (L"installed-fixture-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
        fs::create_directory(base);
        Key key; auto native = Package(key, 1, "First"), next = Package(key, 1, "Next"), multi = Package(key, 3, "Multi");
        const auto Root = [&](const wchar_t* name) { const auto root = base / name; fs::create_directory(root); Write(root / L"signature-policy.json", Policy(key.publisher)); return root; };
        std::string error; InstalledSnapshot snapshot; StoreChangeReview review; StoreChangeResult result; std::atomic<bool> cancel = false;
        const StoreChangeConsent yes{true,true,true};
        Check(ReadInstalledStore(base / L"missing" / L"child", snapshot, error) && snapshot.missing && snapshot.entries.empty() && !fs::exists(base / L"missing"), "missing snapshot creates no root/lock/policy", error);
        Check(!ReadInstalledStore(L"relative", snapshot, error), "relative root rejected", error);
        const auto root = Root(L"native"); Install(root, native);
        Check(ReadInstalledStore(root, snapshot, error) && !snapshot.missing && snapshot.entries.size() == 1 && !snapshot.entries[0].enabled && snapshot.entries[0].native_code && snapshot.entries[0].publisher_id == key.publisher.id && snapshot.entries[0].error.empty(), "disabled registry record displayed with verified metadata", error);
        Check(snapshot.entries[0].version.empty(), "a manifest without showcase.version reports no package version", error);
        {
            const auto versioned_root = Root(L"versioned"); Install(versioned_root, VersionedPackage(key, "Versioned", "1.0.23-dev.1"));
            Check(ReadInstalledStore(versioned_root, snapshot, error) && snapshot.entries.size() == 1 && snapshot.entries[0].error.empty() &&
                  snapshot.entries[0].version == "1.0.23-dev.1", "signed showcase.version is reported as the package version", error);
        }
        Check(ReadInstalledStore(root, snapshot, error) && snapshot.entries.size() == 1, "native snapshot reread", error);
        const auto dll = root / L"binaries" / (native.Declaration().native->sha256 + ".dll");
        fs::rename(dll, dll.wstring() + L".held");
        Check(ReadInstalledStore(root, snapshot, error) && snapshot.entries[0].error.empty(), "snapshot does not read large payload", error);
        Check(!ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Enable, review, error), "enable rejects missing payload", error);
        fs::rename(dll.wstring() + L".held", dll);
        Check(ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Enable, review, error) && review.native_code && !review.added_resources.empty(), "enable review validates native payload and discloses resources", error);
        auto consent = yes; consent.native_execution = false;
        Check(!CommitStoreChange(root, review, consent, cancel, result, error) && error == "native_confirmation_required", "enable independently requires native consent", error);
        consent = yes; consent.added_resources = false;
        Check(!CommitStoreChange(root, review, consent, cancel, result, error) && error == "resource_confirmation_required", "enable independently requires resource consent", error);
        Check(!CommitStoreChange(root, review, {}, cancel, result, error), "no implicit management approval", error);
        const auto another = Root(L"another"); Install(another, native);
        Check(!CommitStoreChange(another, review, yes, cancel, result, error) && error == "store_review_stale", "root replay rejected", error);
        const auto identity_root = Root(L"identity"); Install(identity_root, native);
        StoreChangeReview identity_review;
        Check(ReviewStoreChange(identity_root, native.Declaration().id, StoreChangeAction::Enable, identity_review, error), "prepare directory identity review", error);
        fs::rename(identity_root, base / L"identity-original");
        fs::copy(base / L"identity-original", identity_root, fs::copy_options::recursive);
        Check(!CommitStoreChange(identity_root, identity_review, yes, cancel, result, error) && error == "store_review_stale", "same-path store replacement with identical bytes is stale", error);
        const auto policy_bytes = Read(root / L"signature-policy.json");
        Write(root / L"signature-policy.json", policy_bytes + " ");
        Check(!CommitStoreChange(root, review, yes, cancel, result, error) && error == "store_review_stale", "exact policy digest binds execution review", error);
        Write(root / L"signature-policy.json", policy_bytes);
        Check(!ReviewStoreChange(root, native.Declaration().id, static_cast<StoreChangeAction>(99), identity_review, error), "unknown management action rejected", error);
        const auto original = Read(root / L"registry.json");
        Write(root / L"registry.json", original + " ");
        Check(!CommitStoreChange(root, review, yes, cancel, result, error) && error == "store_review_stale", "exact registry digest binds review", error);
        Write(root / L"registry.json", original);
        Write(dll, "tampered");
        Check(!CommitStoreChange(root, review, yes, cancel, result, error) && Read(root / L"registry.json") == original, "commit revalidates payload and preserves registry on tamper", error);
        Write(dll, Pe()); cancel = true; result = {false,false};
        Check(!CommitStoreChange(root, review, yes, cancel, result, error) && !result.changed && Read(root / L"registry.json") == original, "pre-cancel writes nothing", error);
        cancel = false;
        Check(!testing::CommitStoreChangeWithHook(root, review, yes, cancel, result, error, [&] { cancel = true; }) && Read(root / L"registry.json") == original, "cancel at publication gate preserves registry", error);
        cancel = false; HANDLE held = INVALID_HANDLE_VALUE;
        const auto atomic = testing::CommitStoreChangeWithHook(root, review, yes, cancel, result, error, [&] { held = CreateFileW((root / L"registry.json").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr); });
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        Check(!atomic && Read(root / L"registry.json") == original, "atomic rename failure preserves registry", error);
        Check(CommitStoreChange(root, review, yes, cancel, result, error) && result.changed && result.restart_required, "enable commits and reports restart", error);
        Check(!CommitStoreChange(root, review, yes, cancel, result, error) && error == "store_review_stale", "entry enabled mutation makes old review stale", error);
        Check(ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Enable, review, error) && CommitStoreChange(root, review, yes, cancel, result, error) && !result.changed && !result.restart_required, "already enabled is idempotent", error);
        Write(dll, "bad");
        Check(ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Disable, review, error) && CommitStoreChange(root, review, {true,false,false}, cancel, result, error) && result.changed, "disable never executes or reads bad payload", error);
        Write(dll, Pe()); Install(root, next);
        Check(ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Rollback, review, error) && review.previous_revision == native.Revision(), "rollback reviews previous revision", error);
        consent = yes; consent.native_execution = false;
        Check(!CommitStoreChange(root, review, consent, cancel, result, error), "rollback independently requires native grant", error);
        Write(dll, "bad");
        Check(!CommitStoreChange(root, review, yes, cancel, result, error), "rollback verifies old payload again", error);
        Write(dll, Pe());
        Check(CommitStoreChange(root, review, yes, cancel, result, error) && result.restart_required && ReadInstalledStore(root, snapshot, error) && snapshot.entries[0].revision == native.Revision() && snapshot.entries[0].previous_revision == next.Revision() && !snapshot.entries[0].enabled, "rollback swaps revisions and retains disabled state", error);
        const auto manifest = root / L"versions" / (native.Revision() + ".json");
        Write(manifest, "bad");
        Check(ReadInstalledStore(root, snapshot, error) && !snapshot.entries[0].error.empty(), "bad manifest remains visible with per-entry error", error);
        Check(!ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Enable, review, error) && !ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Rollback, review, error), "bad active manifest cannot enable or rollback", error);
        Check(ReviewStoreChange(root, native.Declaration().id, StoreChangeAction::Uninstall, review, error) && CommitStoreChange(root, review, {true,false,false}, cancel, result, error) && result.restart_required && fs::exists(manifest) && fs::exists(dll) && fs::exists(root / L"signature-policy.json") && ReadInstalledStore(root, snapshot, error) && snapshot.entries.empty(), "explicit uninstall removes only registry row and retains bad immutable files and policy", error);
        {
            // A local unsigned install can exist before any publisher has
            // been trusted. Recreate that on-disk layout using native fixtures.
            const auto dev_base = base / L"unsigned-management";
            const auto dev_root = dev_base / L"extensions";
            const auto dev_dir = dev_base / L"extensions-dev";
            fs::create_directories(dev_root);
            fs::create_directories(dev_dir);
            const auto dev_policy = dev_root / L"signature-policy.json";
            const auto dev_mode = dev_dir / L"developer-mode.json";
            Write(dev_policy, Policy(key.publisher));
            Install(dev_root, native); Install(dev_root, next);
            const auto old_sig = dev_root / L"versions" / (native.Revision() + ".sig.json");
            const auto new_sig = dev_root / L"versions" / (next.Revision() + ".sig.json");
            fs::remove(old_sig); fs::remove(new_sig); fs::remove(dev_policy);
            const auto id = next.Declaration().id;
            const auto reg = dev_root / L"registry.json";
            const auto disabled = Read(reg);
            StoreChangeReview dev_review;
            StoreChangeResult dev_result;
            Check(!ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                !ReviewStoreChange(dev_root, id, StoreChangeAction::Rollback, dev_review, error) &&
                Read(reg) == disabled, "missing policy does not authorize unsigned management with developer mode off", error);
            Write(dev_mode, R"({"formatVersion":1,"enabled":true})");
            Check(ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                dev_review.policy_revision.empty() && dev_review.publisher_id.empty() &&
                dev_review.native_code && !dev_review.added_resources.empty(),
                "developer enable works before publisher policy initialization and discloses permissions", error);
            Check(!CommitStoreChange(dev_root, dev_review, {}, cancel, dev_result, error) &&
                error == "store_confirmation_required" && Read(reg) == disabled,
                "unsigned enable requires explicit approval", error);
            Check(!CommitStoreChange(dev_root, dev_review, {true,false,true}, cancel, dev_result, error) &&
                error == "native_confirmation_required" && Read(reg) == disabled,
                "unsigned enable requires native consent", error);
            Check(!CommitStoreChange(dev_root, dev_review, {true,true,false}, cancel, dev_result, error) &&
                error == "resource_confirmation_required" && Read(reg) == disabled,
                "unsigned enable requires resource consent", error);
            Write(dev_policy, Policy(key.publisher));
            Check(!CommitStoreChange(dev_root, dev_review, yes, cancel, dev_result, error) &&
                error == "store_review_stale" && Read(reg) == disabled,
                "policy appearing after review makes unsigned authorization stale", error);
            fs::remove(dev_policy);
            fs::remove(dev_mode);
            Check(!CommitStoreChange(dev_root, dev_review, yes, cancel, dev_result, error) &&
                Read(reg) == disabled, "developer mode revoked after review prevents unsigned enable", error);
            Write(dev_mode, R"({"formatVersion":1,"enabled":true})");
            Write(dev_policy, "bad");
            Check(!ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                Read(reg) == disabled, "malformed existing policy is not treated as absent", error);
            fs::remove(dev_policy);
            Write(new_sig, next.SignatureBytes());
            Check(!ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                Read(reg) == disabled, "signed revision still requires its publisher policy in developer mode", error);
            fs::remove(new_sig);
            const auto dev_dll = dev_root / L"binaries" / (next.Declaration().native->sha256 + ".dll");
            Write(dev_dll, "tampered");
            Check(!ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                Read(reg) == disabled, "unsigned management still validates the native payload", error);
            Write(dev_dll, Pe());
            Check(ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                CommitStoreChange(dev_root, dev_review, yes, cancel, dev_result, error) &&
                dev_result.changed && !fs::exists(dev_policy),
                "developer enable succeeds without writing or weakening a signature policy", error);
            Check(ReviewStoreChange(dev_root, id, StoreChangeAction::Disable, dev_review, error) &&
                CommitStoreChange(dev_root, dev_review, {true,false,false}, cancel, dev_result, error) &&
                ReviewStoreChange(dev_root, id, StoreChangeAction::Enable, dev_review, error) &&
                CommitStoreChange(dev_root, dev_review, yes, cancel, dev_result, error) &&
                ReadInstalledStore(dev_root, snapshot, error) && snapshot.entries.size() == 1 &&
                snapshot.entries[0].enabled && !fs::exists(dev_policy),
                "unsigned extension can be disabled and re-enabled without publisher policy", error);
            Check(ReviewStoreChange(dev_root, id, StoreChangeAction::Rollback, dev_review, error) &&
                CommitStoreChange(dev_root, dev_review, yes, cancel, dev_result, error) &&
                ReadInstalledStore(dev_root, snapshot, error) && snapshot.entries.size() == 1 &&
                snapshot.entries[0].revision == native.Revision() && !fs::exists(dev_policy),
                "developer rollback to unsigned revision works without publisher policy", error);
        }
        const auto multi_root = Root(L"multi"); Install(multi_root, multi);
        Write(multi_root / L"packages" / multi.Revision() / L"extra.txt", "unexpected");
        Check(!ReviewStoreChange(multi_root, multi.Declaration().id, StoreChangeAction::Enable, review, error), "multi-file extra member rejected", error);
        // Construct signed historic revisions to test permission and publisher boundaries.
        const auto history = Root(L"history"); Install(history, native); Install(history, next);
        auto registry = pulse::json::Value{}; pulse::json::Parse(Read(history / L"registry.json"), registry);
        auto modified = pulse::json::Value{}; pulse::json::Parse(native.ManifestBytes(), modified);
        auto resources = modified.find("resources") ? *modified.find("resources") : Value::Array(); resources.push("context.read"); modified.set("resources", resources);
        const auto old_bytes = pulse::json::Serialize(modified); const auto old_rev = PackageRevision(old_bytes);
        Write(history / L"versions" / (old_rev + ".json"), old_bytes); Write(history / L"versions" / (old_rev + ".sig.json"), key.Sign(old_bytes));
        auto entries = Value::Array(); auto item = registry.find("packages")->items()[0]; item.set("previousRevision", old_rev); entries.push(item); registry.set("packages", entries); Write(history / L"registry.json", pulse::json::Serialize(registry));
        Check(ReviewStoreChange(history, native.Declaration().id, StoreChangeAction::Rollback, review, error) && review.added_resources == std::vector<std::string>{"context.read"}, "rollback discloses only newly added resources", error);
        consent = yes; consent.added_resources = false;
        Check(!CommitStoreChange(history, review, consent, cancel, result, error) && error == "resource_confirmation_required", "rollback requires added-resource authorization", error);
        Key other; auto policy = Value{}; pulse::json::Parse(Policy(key.publisher), policy); auto pins = *policy.find("publishers"); auto pin = Value::Object(); pin.set("id", other.publisher.id); pin.set("publicKey", other.publisher.public_key); pins.push(pin); policy.set("publishers", pins); Write(history / L"signature-policy.json", pulse::json::Serialize(policy));
        Write(history / L"versions" / (old_rev + ".sig.json"), other.Sign(old_bytes));
        Check(!ReviewStoreChange(history, native.Declaration().id, StoreChangeAction::Rollback, review, error) && error == "installed_publisher_mismatch", "rollback refuses another trusted publisher takeover", error);
        const auto signature_path = identity_root / L"versions" / (native.Revision() + ".sig.json");
        Write(signature_path, "bad");
        Check(ReadInstalledStore(identity_root, snapshot, error) && !snapshot.entries[0].error.empty() && !ReviewStoreChange(identity_root, native.Declaration().id, StoreChangeAction::Enable, review, error), "bad detached signature shown and cannot enable", error);
        Write(signature_path, native.SignatureBytes());
        // A valid signature and matching payload hash must still pass production PE validation.
        auto pe_manifest = Value{}; pulse::json::Parse(native.ManifestBytes(), pe_manifest);
        auto pe_native = *pe_manifest.find("native"); pe_native.set("sha256", PackageRevision("not PE")); pe_manifest.set("native", pe_native);
        const auto pe_bytes = pulse::json::Serialize(pe_manifest); const auto pe_revision = PackageRevision(pe_bytes);
        Write(identity_root / L"versions" / (pe_revision + ".json"), pe_bytes); Write(identity_root / L"versions" / (pe_revision + ".sig.json"), key.Sign(pe_bytes));
        Write(identity_root / L"binaries" / (PackageRevision("not PE") + ".dll"), "not PE");
        auto pe_registry = Value{}; pulse::json::Parse(Read(identity_root / L"registry.json"), pe_registry);
        auto pe_entry = pe_registry.find("packages")->items()[0]; pe_entry.set("activeRevision", pe_revision); auto pe_entries = Value::Array(); pe_entries.push(pe_entry); pe_registry.set("packages", pe_entries);
        const auto identity_registry = Read(identity_root / L"registry.json"); Write(identity_root / L"registry.json", pulse::json::Serialize(pe_registry));
        Check(!ReviewStoreChange(identity_root, native.Declaration().id, StoreChangeAction::Enable, review, error) && error.find("PE32+") != std::string::npos, "signed matching-hash malformed PE cannot enable", error);
        Write(identity_root / L"registry.json", identity_registry);
        {
            InstalledStoreService real;
            const auto refresh = real.Refresh(identity_root);
            const auto timeout = std::chrono::seconds(10);
            const bool initial_ready = real.WaitForPhase(refresh, InstalledStorePhase::Ready, timeout);
            const auto initial = real.GetSnapshot();
            Check(initial_ready && initial.installed_current && initial.installed && initial.installed->entries.size() == 1,
                "real worker reads disabled registry snapshot");
            const HANDLE locked_registry = CreateFileW((identity_root / L"registry.json").c_str(), GENERIC_READ, 0,
                nullptr, OPEN_EXISTING, 0, nullptr);
            if (locked_registry == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot pin isolated registry");
            const auto blocked_refresh = real.Refresh(identity_root);
            const bool read_failed = real.WaitForPhase(blocked_refresh, InstalledStorePhase::Failed, timeout);
            const auto blocked = real.GetSnapshot();
            CloseHandle(locked_registry);
            Check(read_failed && !blocked.installed_current && blocked.installed == initial.installed,
                "failed refresh retains last installed rows without treating them as current");
            const auto recovered = real.Refresh(identity_root);
            Check(real.WaitForPhase(recovered, InstalledStorePhase::Ready, timeout) && real.GetSnapshot().installed_current &&
                real.GetSnapshot().installed && real.GetSnapshot().installed != initial.installed,
                "registry read after releasing the lock restores authoritative installed status");
            const auto prepare = real.PrepareChange(identity_root, native.Declaration().id, StoreChangeAction::Enable);
            Check(real.WaitForPhase(prepare, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) && real.Confirm(prepare, yes) && real.WaitForPhase(prepare, InstalledStorePhase::Changed, std::chrono::seconds(10)) && real.GetSnapshot().installed->entries[0].enabled && real.GetSnapshot().pending_restart, "real worker commits enable then refreshes persisted rows");
            const auto again = real.PrepareChange(identity_root, native.Declaration().id, StoreChangeAction::Enable);
            Check(real.WaitForPhase(again, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) && real.Confirm(again, yes) && real.WaitForPhase(again, InstalledStorePhase::Changed, std::chrono::seconds(10)) && real.GetSnapshot().pending_restart, "idempotent worker commit cannot clear pending restart");
        }
        // Deterministic worker gates: stale completion and sticky post-commit restart.
        Gate gate; InstalledStoreService::Operations ops;
        ops.read = [&](const fs::path&, InstalledSnapshot& out, std::string&) { gate.Enter(); out.root = root; return true; };
        InstalledStoreService worker(ops);
        const auto first_gen = worker.Refresh(root); Check(gate.Wait(), "worker refresh reached CV gate");
        const auto latest = worker.PrepareChange(history, native.Declaration().id, StoreChangeAction::Disable);
        gate.Release();
        Check(worker.WaitForPhase(latest, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) && worker.GetSnapshot().generation != first_gen, "new generation discards stale refresh completion");
        Check(!worker.Confirm(first_gen, yes), "old generation confirmation rejected"); worker.Stop();
        Gate commit_gate; InstalledStoreService::Operations late_ops;
        late_ops.review = [](const fs::path& path, const std::string& id, StoreChangeAction action, StoreChangeReview& out, std::string&) { out.root = path; out.id = id; out.action = action; return true; };
        late_ops.commit = [&](const fs::path&, const StoreChangeReview&, const StoreChangeConsent&, const std::atomic<bool>&, StoreChangeResult& out, std::string&) { commit_gate.Enter(); out = {true,true}; return true; };
        InstalledStoreService late(late_ops); const auto gen = late.PrepareChange(root, "test.archive", StoreChangeAction::Disable);
        Check(late.WaitForPhase(gen, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) && late.Confirm(gen, yes) && !late.Confirm(gen, yes), "confirmation consumed exactly once");
        Check(commit_gate.Wait(), "commit reached CV gate"); late.Cancel(); commit_gate.Release();
        Check(late.WaitForPendingRestart(std::chrono::seconds(10)), "late successful commit preserves restart across cancel");
        late.Stop(); Check(late.GetSnapshot().pending_restart, "Stop cannot clear sticky restart");
        Gate stop_gate; InstalledStoreService::Operations stop_ops;
        stop_ops.review = late_ops.review;
        stop_ops.commit = [&](const fs::path&, const StoreChangeReview&, const StoreChangeConsent&, const std::atomic<bool>&, StoreChangeResult& out, std::string&) { stop_gate.Enter(); out = {true,true}; return true; };
        InstalledStoreService stopping(stop_ops); const auto stop_gen = stopping.PrepareChange(root, "test.archive", StoreChangeAction::Disable);
        Check(stopping.WaitForPhase(stop_gen, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) && stopping.Confirm(stop_gen, yes) && stop_gate.Wait(), "Stop test reaches commit gate");
        stopping.Stop(); stop_gate.Release();
        Check(stopping.WaitForPendingRestart(std::chrono::seconds(10)), "successful commit after Stop remains pending restart");
        std::atomic<bool> throw_once = true; InstalledStoreService::Operations recovery_ops;
        recovery_ops.read = [&](const fs::path&, InstalledSnapshot&, std::string&) { if (throw_once.exchange(false)) throw std::runtime_error("injected"); return true; };
        InstalledStoreService recovery(recovery_ops); const auto failed_gen = recovery.Refresh(root);
        Check(recovery.WaitForPhase(failed_gen, InstalledStorePhase::Failed, std::chrono::seconds(10)), "worker converts exception to failure");
        const auto recovered = recovery.Refresh(root);
        Check(recovery.WaitForPhase(recovered, InstalledStorePhase::Ready, std::chrono::seconds(10)), "worker accepts work after exception");
        {
            StoreGcResult gc;
            Check(GcInstalledStore(base / L"gc-missing" / L"child", gc, error) && gc == StoreGcResult{} &&
                !fs::exists(base / L"gc-missing"),
                "GcInstalledStore on missing root is a safe no-op without creating directories", error);
            Check(!GcInstalledStore(L"relative-gc", gc, error),
                "GcInstalledStore rejects relative store path", error);

            const auto gc_root = Root(L"gc-store");
            Write(gc_root / L"crash-disabled.txt", "keep-crash-disabled\n");
            Write(gc_root / L"native-crashed.txt", "keep-native-crashed\n");
            auto pe1 = Pe(), pe2 = Pe(), pe3 = Pe();
            pe1[500] = 1; pe2[500] = 2; pe3[500] = 3;
            const auto v1 = CustomPackage(key, 1, pe1, "test.archive", "V1");
            const auto v2 = CustomPackage(key, 1, pe2, "test.archive", "V2");
            const auto v3 = CustomPackage(key, 1, pe3, "test.archive", "V3");
            const auto m1 = CustomPackage(key, 3, pe1, "test.multi", "M1");
            const auto m2 = CustomPackage(key, 3, pe2, "test.multi", "M2");
            const auto m3 = CustomPackage(key, 3, pe3, "test.multi", "M3");
            Install(gc_root, v1); Install(gc_root, v2); Install(gc_root, v3);
            Install(gc_root, m1); Install(gc_root, m2); Install(gc_root, m3);
            const std::string rot_sidecar = "{\"rotation\":1}";
            const auto v1_rot = gc_root / L"versions" / (v1.Revision() + ".rotation.json");
            Write(v1_rot, rot_sidecar);
            const auto saved_reg = Read(gc_root / L"registry.json");
            const auto saved_pol = Read(gc_root / L"signature-policy.json");

            const auto v1_json = gc_root / L"versions" / (v1.Revision() + ".json");
            const auto v1_sig = gc_root / L"versions" / (v1.Revision() + ".sig.json");
            const auto pe1_dll = gc_root / L"binaries" / (v1.Declaration().native->sha256 + ".dll");
            const auto m1_dir = gc_root / L"packages" / m1.Revision();
            const uint64_t m1_ver_bytes = fs::file_size(gc_root / L"versions" / (m1.Revision() + ".json")) +
                fs::file_size(gc_root / L"versions" / (m1.Revision() + ".sig.json"));
            uint64_t expected_second_sweep = fs::file_size(v1_json) + fs::file_size(v1_sig) +
                fs::file_size(v1_rot) + fs::file_size(pe1_dll);
            for (const auto& entry : fs::directory_iterator(m1_dir)) expected_second_sweep += fs::file_size(entry.path());

            HANDLE lock_sig = CreateFileW(v1_sig.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            HANDLE lock_dll = CreateFileW(pe1_dll.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            HANDLE lock_pkg = CreateFileW((m1_dir / L"test.dll").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            const bool locks_open = lock_sig != INVALID_HANDLE_VALUE && lock_dll != INVALID_HANDLE_VALUE && lock_pkg != INVALID_HANDLE_VALUE;
            const bool first_gc = locks_open && GcInstalledStore(gc_root, gc, error);
            if (lock_sig != INVALID_HANDLE_VALUE) CloseHandle(lock_sig);
            if (lock_dll != INVALID_HANDLE_VALUE) CloseHandle(lock_dll);
            if (lock_pkg != INVALID_HANDLE_VALUE) CloseHandle(lock_pkg);
            Check(first_gc && gc.removed_versions == 1 && gc.removed_binaries == 0 && gc.removed_packages == 0 &&
                gc.skipped_locked == 3 && gc.reclaimed_bytes == m1_ver_bytes &&
                fs::exists(v1_json) && fs::exists(v1_sig) && fs::exists(v1_rot) &&
                fs::exists(pe1_dll) && fs::exists(m1_dir / L"test.dll") && fs::exists(m1_dir / L"data1.txt"),
                "GcInstalledStore skips locked version/binary/package groups without partial deletion", error);

            StoreGcResult gc2;
            Check(GcInstalledStore(gc_root, gc2, error) &&
                gc2.removed_versions == 1 && gc2.removed_binaries == 1 && gc2.removed_packages == 1 &&
                gc2.skipped_locked == 0 && gc2.reclaimed_bytes == expected_second_sweep &&
                !fs::exists(v1_json) && !fs::exists(v1_sig) && !fs::exists(v1_rot) &&
                !fs::exists(pe1_dll) && !fs::exists(m1_dir),
                "GcInstalledStore sweeps orphaned versions, rotation sidecar, binaries, and multi-file packages once unlocked", error);
            Check(fs::exists(gc_root / L"versions" / (v2.Revision() + ".json")) &&
                fs::exists(gc_root / L"versions" / (v3.Revision() + ".json")) &&
                fs::exists(gc_root / L"binaries" / (v2.Declaration().native->sha256 + ".dll")) &&
                fs::exists(gc_root / L"binaries" / (v3.Declaration().native->sha256 + ".dll")) &&
                fs::exists(gc_root / L"packages" / m2.Revision() / L"test.dll") &&
                fs::exists(gc_root / L"packages" / m3.Revision() / L"test.dll") &&
                Read(gc_root / L"registry.json") == saved_reg &&
                Read(gc_root / L"signature-policy.json") == saved_pol &&
                Read(gc_root / L"crash-disabled.txt") == "keep-crash-disabled\n" &&
                Read(gc_root / L"native-crashed.txt") == "keep-native-crashed\n",
                "GcInstalledStore preserves activeRevision, previousRevision, registry, policy, and crash markers");

            StoreGcResult gc3;
            Check(GcInstalledStore(gc_root, gc3, error) && gc3 == StoreGcResult{},
                "GcInstalledStore is idempotent when no orphans remain", error);

            Check(ReviewStoreChange(gc_root, "test.archive", StoreChangeAction::Uninstall, review, error) &&
                CommitStoreChange(gc_root, review, {true, false, false}, cancel, result, error),
                "uninstall test.archive before GC sweep", error);
            StoreGcResult gc4;
            Check(GcInstalledStore(gc_root, gc4, error) &&
                gc4.removed_versions == 2 && gc4.removed_binaries == 2 && gc4.removed_packages == 0 &&
                !fs::exists(gc_root / L"binaries" / (v2.Declaration().native->sha256 + ".dll")) &&
                !fs::exists(gc_root / L"binaries" / (v3.Declaration().native->sha256 + ".dll")) &&
                fs::exists(gc_root / L"packages" / m3.Revision() / L"test.dll"),
                "GcInstalledStore reclaims uninstalled package revisions while keeping remaining packages", error);
        }
        {
            const auto HexStem = [](std::string_view id) {
                constexpr wchar_t digits[] = L"0123456789abcdef";
                std::wstring stem = L"pkg-";
                for (unsigned char c : id) {
                    stem += digits[c >> 4];
                    stem += digits[c & 15];
                }
                return stem;
            };
            const auto empty_data_root = base / L"empty-purge-root";
            fs::create_directory(empty_data_root);
            const auto missing_purge = pulse::extensions::PurgeOwnSettings(empty_data_root.wstring(), "test.archive");
            Check(missing_purge.get_bool("ok") && missing_purge.find("data") &&
                !missing_purge.find("data")->get_bool("deleted") &&
                !fs::exists(empty_data_root / L"extension-settings"),
                "PurgeOwnSettings is idempotent and creates no directory when extension-settings is absent");

            const auto purge_data_root = base / L"purge-data-root";
            fs::create_directory(purge_data_root);
            const auto purge_store = purge_data_root / L"extensions";
            fs::create_directory(purge_store);
            Write(purge_store / L"signature-policy.json", Policy(key.publisher));
            const auto other_pkg = CustomPackage(key, 1, Pe(), "test.other", "Other");
            Install(purge_store, native);
            Install(purge_store, other_pkg);

            const auto w1 = pulse::extensions::WriteOwnSetting(
                purge_data_root.wstring(), "test.archive", "theme", std::string("dark"), 0, [] { return true; });
            const auto w2 = pulse::extensions::WriteOwnSetting(
                purge_data_root.wstring(), "test.other", "mode", std::string("fast"), 0, [] { return true; });
            const auto archive_settings = purge_data_root / L"extension-settings" / (HexStem("test.archive") + L".json");
            const auto archive_lock = purge_data_root / L"extension-settings" / (HexStem("test.archive") + L".lock");
            const auto other_settings = purge_data_root / L"extension-settings" / (HexStem("test.other") + L".json");
            Check(w1.get_bool("ok") && w2.get_bool("ok") && fs::exists(archive_settings) && fs::exists(other_settings),
                "WriteOwnSetting persists per-package settings under data_root/extension-settings");

            InstalledStoreService purge_service;
            const auto prep_keep = purge_service.PrepareChange(purge_store, "test.archive", StoreChangeAction::Uninstall);
            Check(purge_service.WaitForPhase(prep_keep, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) &&
                purge_service.Confirm(prep_keep, {true, false, false}) &&
                purge_service.WaitForPhase(prep_keep, InstalledStorePhase::Changed, std::chrono::seconds(10)) &&
                !purge_service.GetSnapshot().purged_package_id.has_value() &&
                fs::exists(archive_settings),
                "Uninstall with default purge_data == false retains extension-settings file and reports no purged_package_id");
            const auto kept_read = pulse::extensions::ReadOwnSettings(purge_data_root.wstring(), "test.archive");
            int64_t kept_version = -1;
            Check(kept_read.get_bool("ok") && kept_read.find("data") &&
                kept_read.find("data")->find("version") && kept_read.find("data")->find("version")->get_int(kept_version) &&
                kept_version == 1 && kept_read.find("data")->find("values") &&
                kept_read.find("data")->find("values")->get_string("theme") == "dark",
                "Retained settings remain readable after default uninstall");

            Install(purge_store, native);
            const auto prep_purge = purge_service.PrepareChange(purge_store, "test.archive", StoreChangeAction::Uninstall);
            Check(purge_service.WaitForPhase(prep_purge, InstalledStorePhase::AwaitingConfirmation, std::chrono::seconds(10)) &&
                purge_service.Confirm(prep_purge, {true, false, false, true}) &&
                purge_service.WaitForPhase(prep_purge, InstalledStorePhase::Changed, std::chrono::seconds(10)),
                "Uninstall with purge_data == true commits through InstalledStoreService");
            const auto purged_snap = purge_service.GetSnapshot();
            Check(purged_snap.purged_package_id == std::optional<std::string>{"test.archive"} &&
                !fs::exists(archive_settings) && !fs::exists(archive_lock) && fs::exists(other_settings),
                "Uninstall with purge_data == true deletes target settings + lock, preserves other packages, and reports purged_package_id");
            const auto reset_read = pulse::extensions::ReadOwnSettings(purge_data_root.wstring(), "test.archive");
            const auto other_read = pulse::extensions::ReadOwnSettings(purge_data_root.wstring(), "test.other");
            int64_t reset_version = -1;
            Check(reset_read.get_bool("ok") && reset_read.find("data") &&
                reset_read.find("data")->find("version") && reset_read.find("data")->find("version")->get_int(reset_version) &&
                reset_version == 0 && other_read.get_bool("ok") &&
                other_read.find("data")->find("values")->get_string("mode") == "fast",
                "Purged package settings reset to empty version 0 while sibling package settings remain intact");

            std::vector<std::wstring> trusted;
            pulse::extensions::GrantPublishTrust(trusted, key.publisher.id, "test.archive");
            pulse::extensions::GrantPublishTrust(trusted, other.publisher.id, "test.archive");
            pulse::extensions::GrantPublishTrust(trusted, "", "test.archive");
            trusted.push_back(L"test.archive");
            pulse::extensions::GrantPublishTrust(trusted, key.publisher.id, "test.other");
            pulse::extensions::GrantPublishTrust(trusted, "", "test.other");
            const size_t removed_trust = pulse::extensions::RevokePublishTrustForPackage(trusted, *purged_snap.purged_package_id);
            Check(removed_trust == 4 &&
                !pulse::extensions::IsPublishTrusted(trusted, key.publisher.id, "test.archive") &&
                !pulse::extensions::IsPublishTrusted(trusted, other.publisher.id, "test.archive") &&
                !pulse::extensions::IsPublishTrusted(trusted, "", "test.archive") &&
                pulse::extensions::IsPublishTrusted(trusted, key.publisher.id, "test.other") &&
                pulse::extensions::IsPublishTrusted(trusted, "", "test.other") &&
                trusted.size() == 2,
                "RevokePublishTrustForPackage removes signed, rotated, unsigned, and legacy trust only for uninstalled package");

            const auto next_refresh = purge_service.Refresh(purge_store);
            Check(purge_service.WaitForPhase(next_refresh, InstalledStorePhase::Ready, std::chrono::seconds(10)) &&
                !purge_service.GetSnapshot().purged_package_id.has_value(),
                "Subsequent Refresh clears snapshot.purged_package_id");
        }
        std::cout << passed << " passed, " << failed << " failed\n";
        return failed ? 1 : 0;
    } catch (const std::exception& e) { std::cout << "[FAIL] exception: " << e.what() << '\n'; return 1; }
}
