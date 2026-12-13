// Link with the same operation sources as pulse_delete_delivery_test.
// All destructive fixtures are confined to the unique directory below.
#include "../ops/ops_manager.h"
#include "../ops/native_delete_stream.h"
#include "../ops/elevated_delete.h"
#include "../ops/shell_delete_result.h"
#include <filesystem>
#include <fstream>
#include <cstdio>

namespace fs = std::filesystem;
using namespace pulse::ops;

namespace {
OpsManager* skip_worker = nullptr;
std::atomic<bool> skipped{false};
void SkipAfterFirstMutation() {
    if (skipped.load()) return;
    const auto status = skip_worker->Status();
    skipped.store(skip_worker->SkipCurrentItem(status.task_id, status.current_item_token));
}
}

int wmain() {
    const auto root = fs::current_path() / L"bench_data" /
        (L"delete-policy-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (fs::exists(root) || !fs::create_directories(root)) return 2;
    const auto bin = root / L"fake-bin";
    fs::create_directory(bin);
    int failures = 0;
    const auto check = [&](bool ok, const char* note) {
        printf("[%s] %s\n", ok ? "PASS" : "FAIL", note);
        failures += !ok;
    };
    const auto put = [](const fs::path& path) { std::ofstream(path, std::ios::binary) << "same content"; };
    const auto original = root / L"same.txt";
    const auto kept = root / L"keeper.txt";
    const auto unrelated = bin / L"$Runrelated.txt";
    put(original);
    put(unrelated);
    {
        // Never start a journal fixture's worker, even on a failed assertion.
        OpsManager journal;
        const auto file = root / L"old.json";
        std::ofstream(file) << R"({"schema":1,"entries":[{"seq":"1","type":8,"policy":0,"sources":[]},)"
                            << R"({"seq":"2","type":2,"policy":0,"sources":[")"
                            << original.generic_string() << R"("]}]})";
        journal.SetJournalPath(file.wstring());
        check(journal.PendingRecovery().entries.empty(), "legacy empty-bin and unversioned recycle requests are discarded");
        journal.RetryRecovery();
        check(!journal.HasPendingOperations() && fs::exists(original) && fs::exists(unrelated),
              "generic recovery cannot enqueue deletion of replacements or new bin arrivals");
        std::ofstream(file) << R"({"schema":1,"entries":[{"seq":"3","type":3,"policy":0,"sources":["fixture"]}]})";
        journal.SetJournalPath(file.wstring());
        check(journal.PendingRecovery().entries.size() == 1 && !journal.RetryRecovery() && !journal.HasPendingOperations(),
              "legacy permanent deletion remains warning-only");
    }
    std::atomic<bool> cancel{false};
    auto recycle = [&](RecyclePair& pair) {
        const auto version = receipt::Read(original.wstring());
        return native_recycle::RecycleItemNative(original.wstring(), 1024 * 1024, cancel, {}, false,
                                                  bin.wstring(), {}, &version, &pair);
    };
    RecyclePair older, current;
    const auto first = recycle(older);
    check(first.mutated && older.Valid(), "native fake-bin move supplies both identities");
    put(original);
    const auto second = recycle(current);
    ShellTransferResult result;
    check(RecordNativeRecycle(second, true, original.wstring(), result) && result.cancelled &&
          result.sources.size() == 1 && result.destinations.size() == 1 && result.destinations.front() == current.payload,
          "cancellation after rename preserves the undo payload");
    bool mutated = false;
    check(current.Valid() && PurgeRecyclePair(current, mutated) == ERROR_SUCCESS && mutated &&
          !fs::exists(current.payload) && !fs::exists(current.index) && fs::exists(older.payload) &&
          fs::exists(older.index) && fs::exists(unrelated), "purge removes only this task's exact pair at the same original path");
    if (older.Valid()) {
        fs::rename(older.payload, root / L"moved-away");
        put(older.payload);
        mutated = false;
        check(PurgeRecyclePair(older, mutated) == ERROR_FILE_INVALID && !mutated && fs::exists(older.payload) &&
              fs::exists(older.index), "payload replacement and its index survive purge");
    }
    put(original);
    RecyclePair stale_index;
    recycle(stale_index);
    if (stale_index.Valid()) {
        fs::rename(stale_index.index, root / L"old-index");
        put(stale_index.index);
        check(PurgeRecyclePair(stale_index, mutated) == ERROR_FILE_INVALID && fs::exists(stale_index.payload) &&
              fs::exists(stale_index.index), "index replacement blocks payload deletion too");
    } else check(false, "valid synthetic index obtained");
    put(original);
    put(kept);
    const auto duplicate = [](const fs::path& name) {
        const auto v = receipt::Read(name.wstring());
        return DuplicateCleanupFile{name.wstring(), v.bytes, static_cast<uint64_t>(v.written)};
    };
    {
        const auto extra = root / L"protected.txt";
        put(extra);
        DuplicateCleanupGuard guard;
        const auto selected = guard.ValidateSelection({{duplicate(kept), {duplicate(extra)}}},
            {extra.wstring()}, [] { return false; });
        RecyclePair pair;
        const auto* expected = receipt::Find(selected.versions, extra.wstring());
        const auto moved = native_recycle::RecycleItemNative(extra.wstring(), 1024 * 1024, cancel,
            {}, false, bin.wstring(), {}, expected, &pair);
        check(expected && moved.mutated && pair.Valid() && fs::exists(pair.payload) && fs::exists(kept) &&
              !fs::exists(extra), "handle-bound recycle succeeds with the final comparison handles pinned");
    }
    {
        const DuplicateCleanupGroup group{duplicate(kept), {duplicate(original)}};
        auto snapshot = receipt::Capture({kept.wstring(), original.wstring()});
        DuplicateCleanupGuard guard;
        const auto checked = guard.ValidateSelection({group}, {original.wstring()}, [] { return false; }, snapshot);
        check(checked.accepted.size() == 1, "duplicate content compared and handles pinned");
        const auto* v = receipt::Find(checked.versions, original.wstring());
        if (v) {
            fs::rename(original, root / L"moved-duplicate");
            put(original);
            const auto replacement = native_recycle::RecycleItemNative(original.wstring(), 1024 * 1024, cancel, {},
                false, bin.wstring(), {}, v);
            check(replacement.handled && FAILED(replacement.hr) && !replacement.mutated && fs::exists(original),
                  "duplicate replacement after comparison is untouched");
        }
    }
    {
        OpsManager worker;
        OpRequest stale;
        stale.type = OpType::RealDelete;
        stale.sources = {original.wstring()};
        stale.duplicate_cleanup = true;
        stale.duplicate_groups = {{duplicate(kept), {duplicate(original)}}};
        stale.source_versions = receipt::Capture({original.wstring(), kept.wstring()});
        const auto id = worker.Submit(stale);
        fs::rename(kept, root / L"old-keeper");
        put(kept);
        const auto refused = root / L"refused.txt";
        put(refused);
        OpRequest confirm;
        confirm.type = OpType::RealDelete;
        confirm.sources = {refused.wstring()};
        confirm.source_versions = receipt::Capture(confirm.sources);
        fs::rename(refused, root / L"previous-refused");
        put(refused);
        const auto retry = worker.Submit(std::move(confirm));
        const auto good = root / L"good.txt";
        put(good);
        stale.sources = {good.wstring()};
        stale.duplicate_groups = {{duplicate(kept), {duplicate(good)}}};
        stale.source_versions = receipt::Capture({kept.wstring(), good.wstring()});
        const auto valid = worker.Submit(std::move(stale));
        worker.Start([] {}, false);
        const auto start = GetTickCount64();
        while (!worker.FinalStatus(valid) && GetTickCount64() - start < 15000) Sleep(5);
        const auto a = worker.FinalStatus(id), b = worker.FinalStatus(retry), c = worker.FinalStatus(valid);
        check(id && a && a->phase == OpPhase::Failed && fs::exists(original), "keeper replaced after queueing blocks permanent cleanup");
        check(retry && b && b->phase == OpPhase::Failed && fs::exists(refused), "replacement during second confirmation survives");
        check(valid && c && c->phase == OpPhase::Completed && fs::exists(kept) && !fs::exists(good),
              "verified permanent cleanup removes only the confirmed copy");
        worker.Stop();
    }
    {
        const auto waiting = root / L"cancelled.txt";
        put(waiting);
        OpsManager worker;
        OpRequest item;
        item.type = OpType::RealDelete;
        item.sources = {waiting.wstring()};
        auto report = std::make_shared<DeleteReport>();
        item.delete_report = report;
        const auto id = worker.Submit(std::move(item));
        const bool cancelled = id && worker.CancelTask(id);
        worker.Start([] {}, false);
        const auto start = GetTickCount64();
        while (!report->ready.load() && GetTickCount64() - start < 5000) Sleep(5);
        check(cancelled && report->ready.load() && report->completed.empty() && !report->CanPurge() && fs::exists(waiting),
              "queued cancellation closes the requesting card with no successful receipts");
        worker.Stop();
    }
    {
        const auto tree = root / L"partial";
        fs::create_directory(tree);
        for (int i = 0; i < 16; ++i) put(tree / std::to_wstring(i));
        OpsManager worker;
        skip_worker = &worker;
        native_delete::after_mutation = SkipAfterFirstMutation;
        worker.Start([] {}, false);
        OpRequest request;
        request.type = OpType::RealDelete;
        request.sources = {tree.wstring()};
        const auto task = worker.Submit(std::move(request));
        const auto start = GetTickCount64();
        while (!worker.FinalStatus(task) && GetTickCount64() - start < 15000) Sleep(5);
        const auto final = worker.FinalStatus(task);
        const auto remaining = fs::exists(tree) ? std::distance(fs::directory_iterator(tree), fs::directory_iterator{}) : 0;
        check(skipped.load() && remaining > 0 && remaining < 16 && final && final->phase == OpPhase::Failed &&
              final->last_error_hr == HRESULT_FROM_WIN32(ERROR_PARTIAL_COPY) && final->failed_items == 1 &&
              final->failures.size() == 1 && !final->failures.front().retryable && !final->last_error.empty(),
              "skip after first child deletion records a persistent partial failure");
        check(worker.RetryFailedItems(task).empty() && !worker.RetryLockedOperation(task, false),
              "partial tree has no retry or lock replay");
        worker.Stop();
        native_delete::after_mutation = nullptr;
        skip_worker = nullptr;
    }
    {
        bool cancelled = false;
        ShellDeleteResult success, missing, failure;
        success.Post(S_OK);
        failure.Post(E_ACCESSDENIED);
        check(CheckShellDelete(S_OK, S_OK, FALSE, success.Verify(), cancelled) == S_OK &&
              FAILED(CheckShellDelete(S_OK, S_OK, FALSE, missing.Verify(), cancelled)) &&
              FAILED(CheckShellDelete(S_OK, S_OK, FALSE, failure.Verify(), cancelled)),
              "device success needs a positive result for every requested root");
        check(FAILED(CheckShellDelete(S_OK, E_FAIL, FALSE, S_OK, cancelled)), "unavailable abort status cannot report success");
        check(FAILED(CheckShellDelete(S_OK, S_OK, TRUE, S_OK, cancelled)) && cancelled, "device abort defeats aggregate success");
        cancelled = false;
        check(FAILED(CheckShellDelete(S_OK, S_OK, FALSE, E_ABORT, cancelled)) && cancelled, "cancelled device item defeats aggregate success");
        success.Post(S_OK);
        check(FAILED(success.Verify()), "duplicate callback cannot stand in for a missing root");
    }
    if (!failures && fs::weakly_canonical(root) == root && root.parent_path() == fs::current_path() / L"bench_data")
        fs::remove_all(root);
    if (failures) wprintf(L"Fixture retained in %s\n", root.c_str());
    return failures ? 1 : 0;
}
