// Link with the same operation sources as pulse_delete_delivery_test.
// All destructive fixtures are confined to the unique directory below.
#include "../ops/ops_manager.h"
#include "../ops/hard_link_rebase.h"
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
    const auto make_hard_links = [&](const std::wstring& prefix, size_t count, bool read_only = false) {
        std::vector<fs::path> links;
        links.reserve(count);
        const auto base = root / (prefix + L"_0.txt");
        put(base);
        links.push_back(base);
        for (size_t i = 1; i < count; ++i) {
            const auto link = root / (prefix + L"_" + std::to_wstring(i) + L".txt");
            if (!CreateHardLinkW(link.c_str(), base.c_str(), nullptr)) return std::vector<fs::path>{};
            links.push_back(link);
        }
        if (read_only) {
            constexpr DWORD kReadOnlyArchive = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE;
            if (!SetFileAttributesW(base.c_str(), kReadOnlyArchive)) return std::vector<fs::path>{};
            for (const auto& link : links) {
                const DWORD attrs = GetFileAttributesW(link.c_str());
                if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & kReadOnlyArchive) != kReadOnlyArchive)
                    return std::vector<fs::path>{};
            }
        }
        return links;
    };
    const auto to_strings = [](const std::vector<fs::path>& paths) {
        std::vector<std::wstring> out;
        out.reserve(paths.size());
        for (const auto& p : paths) out.push_back(p.wstring());
        return out;
    };
    const auto wait_task = [](OpsManager& worker, uint64_t task, ULONGLONG timeout_ms = 15000) {
        const auto start = GetTickCount64();
        while (!worker.FinalStatus(task) && GetTickCount64() - start < timeout_ms) Sleep(5);
        return worker.FinalStatus(task);
    };
    const auto wait_undo = [](OpsManager& worker, ULONGLONG timeout_ms = 15000) -> std::optional<FinishedTask> {
        const auto start = GetTickCount64();
        while (GetTickCount64() - start < timeout_ms) {
            for (auto& done : worker.DrainFinishedTasks()) {
                if (done.is_undo) return done;
            }
            Sleep(5);
        }
        return {};
    };
    {
        // 1. Permanent delete of 3 read-only (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE) hard links in one batch.
        const auto links = make_hard_links(L"hl_perm", 3, true);
        check(links.size() == 3, "created 3 read-only hard links for permanent delete");
        if (links.size() == 3) {
            OpsManager worker;
            worker.Start([] {}, false);
            OpRequest req;
            req.type = OpType::RealDelete;
            req.sources = to_strings(links);
            req.source_versions = receipt::Capture(req.sources);
            Sleep(25);
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task);
            worker.Stop();
            check(task && final && final->phase == OpPhase::Completed && final->completed_items == 3 &&
                  final->failed_items == 0 && !fs::exists(links[0]) && !fs::exists(links[1]) && !fs::exists(links[2]),
                  "permanent batch delete removes all 3 read-only hard links");
        }
    }
    {
        // 2a. Handle-bound fake-bin recycle of 3 read-only hard links driven by LinkRebase.
        const auto links = make_hard_links(L"hl_fake_bin", 3, true);
        check(links.size() == 3, "created 3 read-only hard links for fake-bin handle-bound recycle");
        if (links.size() == 3) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            Sleep(25);
            receipt::LinkRebase rebase(snapshot, sources);
            check(rebase.Active(), "LinkRebase activates for 3 hard links");
            std::vector<RecyclePair> pairs;
            bool all_ok = true;
            for (const auto& source : sources) {
                const auto* expected = rebase.Find(source);
                rebase.Begin(source, true);
                RecyclePair pair;
                const auto moved = native_recycle::RecycleItemNative(source, 1024 * 1024, cancel, {}, false,
                                                                     bin.wstring(), {}, expected, &pair);
                const bool ok = expected && moved.handled && SUCCEEDED(moved.hr) && moved.mutated &&
                    pair.Valid() && fs::exists(pair.payload) && fs::exists(pair.index) && !fs::exists(source);
                all_ok = all_ok && ok;
                ShellTransferResult transfer;
                RecordNativeRecycle(moved, false, source, transfer);
                rebase.Finish(source, transfer.sources);
                if (pair.Valid()) pairs.push_back(std::move(pair));
            }
            check(all_ok && pairs.size() == 3,
                  "handle-bound fake-bin recycle succeeds for all 3 read-only hard links and produces 3 valid $I/$R pairs");
            for (const auto& pair : pairs) SetFileAttributesW(pair.payload.c_str(), FILE_ATTRIBUTE_NORMAL);
        }
    }
    // On a failed purge or undo only touch exact payloads returned by this
    // worker. Check both the original path in $I and the fixture's file ID.
    const auto cleanup_payload = [&](const std::wstring& original_path, const std::wstring& payload,
                                     const receipt::Snapshot& snapshot) {
        const auto* before = receipt::Find(snapshot, original_path);
        if (!before || payload.empty()) return false;
        const auto pos = payload.find_last_of(L"\\/");
        if (pos == std::wstring::npos || payload.compare(pos + 1, 2, L"$R")) return false;
        auto index = payload;
        index[pos + 2] = L'I';
        if (!fs::exists(payload) && !fs::exists(index)) return true;
        const RecyclePair pair{original_path, payload, index, receipt::Read(payload), receipt::Read(index)};
        pulse::recycle::IndexRecord record;
        if (!pair.Valid() || !before->SameIdentityAndContent(pair.data) ||
            !pulse::recycle::ReadIndex(index, record) || record.original_path != original_path) return false;
        bool removed = false;
        return PurgeRecyclePair(pair, removed) == ERROR_SUCCESS && removed;
    };
    if (RecycleBinAvailable(root.wstring()) && !ReadRecycleBinLimits(root.wstring()).disabled) {
        // 2b. Real Recycle Bin delete of 3 read-only hard links through OpsManager (handle-bound via delete_report).
        const auto links = make_hard_links(L"hl_bin", 3, true);
        check(links.size() == 3, "created 3 read-only hard links for real recycle bin delete");
        if (links.size() == 3) {
            OpsManager worker;
            worker.Start([] {}, false);
            native_recycle::EnableBackgroundQuotaCompaction(false);
            auto report = std::make_shared<DeleteReport>();
            OpRequest req;
            req.type = OpType::RecycleDelete;
            req.sources = to_strings(links);
            const auto standalone = root / L"unrelated-in-batch.txt";
            put(standalone);
            req.sources.insert(req.sources.begin() + 1, standalone.wstring());
            const auto captured = receipt::Capture(req.sources);
            req.source_versions = captured;
            req.delete_report = report;
            Sleep(25);
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task);
            const auto wait_report = GetTickCount64();
            while (!report->ready.load() && GetTickCount64() - wait_report < 5000) Sleep(5);
            if (!report->ready.load()) worker.Stop();
            const bool recycled_all = task && final && final->phase == OpPhase::Completed &&
                final->completed_items == 4 && final->failed_items == 0 && !fs::exists(standalone) &&
                report->completed.size() == 4 && report->pairs.size() == 4 &&
                !fs::exists(links[0]) && !fs::exists(links[1]) && !fs::exists(links[2]);
            check(recycled_all, "real recycle bin batch delete (handle-bound) recycles all 3 read-only hard links");
            OpRequest purge;
            purge.type = OpType::RealDelete;
            purge.purge_batch = report;
            auto versions = std::make_shared<receipt::Sources>();
            bool fresh = report->CanPurge();
            for (const auto& pair : report->pairs) {
                fresh = fresh && pair.data.Same(receipt::Read(pair.payload));
                purge.sources.push_back(pair.payload);
                versions->emplace(pair.payload, pair.data);
            }
            check(fresh, "all published payload versions match before purge");
            purge.source_versions = std::move(versions);
            Sleep(25);
            const auto purge_task = fresh ? worker.Submit(std::move(purge)) : 0;
            const auto purged = purge_task ? wait_task(worker, purge_task) : std::optional<OpStatus>{};
            worker.Stop();
            check(purged && purged->phase == OpPhase::Completed && purged->completed_items == 4 &&
                  purged->failed_items == 0 && std::all_of(report->pairs.begin(), report->pairs.end(),
                      [](const RecyclePair& pair) { return !fs::exists(pair.payload) && !fs::exists(pair.index); }),
                  "production purge removes three hard links and an independent pair using unmodified receipts");
            for (const auto& pair : report->pairs) {
                if (fs::exists(pair.payload) || fs::exists(pair.index))
                    check(cleanup_payload(pair.original, pair.payload, captured), "clean up exact residual test pair");
            }
        }
        // 2c. Ordinary user Recycle Bin delete (no delete_report, MoveFileExW path) of 3 read-only hard links + Undo.
        const auto user_links = make_hard_links(L"hl_user_bin", 3, true);
        check(user_links.size() == 3, "created 3 read-only hard links for ordinary user recycle bin delete");
        if (user_links.size() == 3) {
            OpsManager worker;
            worker.Start([] {}, false);
            native_recycle::EnableBackgroundQuotaCompaction(false);
            OpRequest req;
            req.type = OpType::RecycleDelete;
            req.sources = to_strings(user_links);
            const auto captured = receipt::Capture(req.sources);
            req.source_versions = captured;
            Sleep(25);
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task);
            const bool recycled_all = task && final && final->phase == OpPhase::Completed &&
                final->completed_items == 3 && final->failed_items == 0 &&
                !fs::exists(user_links[0]) && !fs::exists(user_links[1]) && !fs::exists(user_links[2]);
            check(recycled_all, "ordinary user recycle bin batch delete recycles all 3 read-only hard links");
            const auto history = worker.UndoHistory();
            (void)worker.DrainFinishedTasks();
            bool undone_all = false;
            if (worker.CanUndo()) {
                worker.Undo();
                const auto undone = wait_undo(worker);
                undone_all = undone && undone->success &&
                    std::all_of(user_links.begin(), user_links.end(), [&](const auto& path) {
                        const auto restored = receipt::Read(path.wstring());
                        const auto* before = receipt::Find(captured, path.wstring());
                        return before && before->SameIdentityAndContent(restored) &&
                            (restored.attributes & FILE_ATTRIBUTE_READONLY);
                    });
            }
            worker.Stop();
            check(undone_all, "undo restores all 3 read-only hard links from real recycle bin");
            if (!undone_all) {
                for (const auto& item : history.entries) {
                    if (item.entry.task_id != task) continue;
                    for (const auto& [name, payload] : item.entry.recycle_payloads)
                        check(cleanup_payload(name, payload, captured), "clean up exact residual undo pair");
                }
            }
            for (const auto& link : user_links) {
                if (fs::exists(link)) SetFileAttributesW(link.c_str(), FILE_ATTRIBUTE_NORMAL);
            }
        }
    } else {
        printf("[SKIP] Real bin disabled or unavailable for test volume\n");
    }
    {
        // 3. External content modification blocks batch delete of hard links.
        const auto links = make_hard_links(L"hl_mod", 2);
        check(links.size() == 2, "created 2 hard links for content-tamper check");
        if (links.size() == 2) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            Sleep(25);
            { std::ofstream(links[0], std::ios::binary | std::ios::app) << "tampered"; }
            OpsManager worker;
            worker.Start([] {}, false);
            OpRequest req;
            req.type = OpType::RealDelete;
            req.sources = sources;
            req.source_versions = snapshot;
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task);
            worker.Stop();
            check(task && final && final->phase == OpPhase::Failed && final->completed_items == 0 &&
                  final->failed_items == 2 && fs::exists(links[0]) && fs::exists(links[1]),
                  "external content modification blocks hard-link batch delete");
        }
    }
    {
        // 4a. Pre-batch same-size replacement on second hard link is blocked with ERROR_FILE_INVALID.
        // Note: renaming a hard link on NTFS also updates the shared MFT ChangeTime, so pre-batch
        // tampering blocks the first link too (no own mutation has occurred yet).
        const auto links = make_hard_links(L"hl_rep_pre", 2);
        check(links.size() == 2, "created 2 hard links for pre-batch replacement check");
        if (links.size() == 2) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            Sleep(25);
            fs::rename(links[1], root / L"hl_rep_pre_moved.txt");
            put(links[1]);
            OpsManager worker;
            worker.Start([] {}, false);
            OpRequest req;
            req.type = OpType::RealDelete;
            req.sources = sources;
            req.source_versions = snapshot;
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task);
            worker.Stop();
            const bool second_blocked = final && std::any_of(final->failures.begin(), final->failures.end(), [&](const OpFailure& f) {
                return f.source == links[1].wstring() && f.hr == HRESULT_FROM_WIN32(ERROR_FILE_INVALID);
            });
            check(task && final && final->phase == OpPhase::Failed && second_blocked && fs::exists(links[1]),
                  "pre-batch same-size replacement of second hard link fails with ERROR_FILE_INVALID and survives");
        }
    }
    {
        // 4b. Mid-batch same-size replacement after first link succeeds: link 0 deleted,
        // replaced link 1 rejected by identity and fails with ERROR_FILE_INVALID, surviving link 2 still deleted.
        const auto links = make_hard_links(L"hl_rep_mid", 3);
        check(links.size() == 3, "created 3 hard links for mid-batch replacement check");
        if (links.size() == 3) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            Sleep(25);
            receipt::LinkRebase rebase(snapshot, sources);
            rebase.Begin(sources[0]);
            const auto* v0 = rebase.Find(sources[0]);
            const DWORD err0 = v0 ? receipt::RemoveFile(sources[0], *v0, true) : ERROR_FILE_INVALID;
            fs::rename(links[1], root / L"hl_rep_mid_moved.txt");
            put(links[1]);
            rebase.Finish(sources[0], err0 == ERROR_SUCCESS ? std::vector{sources[0]} : std::vector<std::wstring>{});
            const auto* v1 = rebase.Find(sources[1]);
            check(v1 != nullptr, "replacement must retain its original expected identity");
            const DWORD err1 = v1 ? receipt::RemoveFile(sources[1], *v1, true) : ERROR_INVALID_DATA;
            const auto* v2 = rebase.Find(sources[2]);
            const DWORD err2 = v2 ? receipt::RemoveFile(sources[2], *v2, true) : ERROR_FILE_INVALID;
            check(err0 == ERROR_SUCCESS && !fs::exists(links[0]) &&
                  err1 == ERROR_FILE_INVALID && fs::exists(links[1]) &&
                  err2 == ERROR_SUCCESS && !fs::exists(links[2]),
                  "mid-batch same-size replacement fails with ERROR_FILE_INVALID while unaffected siblings succeed");
        }
    }
    {
        const auto links = make_hard_links(L"hl_writer", 3);
        check(links.size() == 3, "created three links for concurrent writer test");
        if (links.size() == 3) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            receipt::LinkRebase rebase(snapshot, sources);
            Sleep(25);
            rebase.Begin(sources[0]);
            const auto* v0 = rebase.Find(sources[0]);
            const DWORD err = v0 ? receipt::RemoveFile(sources[0], *v0, true) : ERROR_INVALID_DATA;
            for (size_t i = 1; i < sources.size(); ++i) {
                receipt::File writer(sources[i], FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
                check(err == ERROR_SUCCESS && !writer && GetLastError() == ERROR_SHARING_VIOLATION,
                      i == 1 ? "sibling writer denied until post-delete version is captured"
                             : "a writer through a third name is also denied");
            }
            rebase.Finish(sources[0], err == ERROR_SUCCESS ? std::vector{sources[0]} : std::vector<std::wstring>{});
            const auto* v1 = rebase.Find(sources[1]);
            check(v1 && v1->Same(receipt::Read(sources[1])), "protected read captures final shared version");
            Sleep(25);
            {
                receipt::File file(sources[1], GENERIC_WRITE, FILE_SHARE_READ);
                constexpr char changed[] = "diff content";
                DWORD written = 0;
                FILETIME last{};
                if (v1) {
                    last.dwLowDateTime = static_cast<DWORD>(v1->written);
                    last.dwHighDateTime = static_cast<DWORD>(v1->written >> 32);
                }
                check(file && v1 && WriteFile(file.Get(), changed, sizeof(changed) - 1, &written, nullptr) &&
                      written == v1->bytes && SetFileTime(file.Get(), nullptr, nullptr, &last),
                      "equal-length rewrite restores LastWriteTime after guard closes");
            }
            check(v1 && v1->SameIdentityAndContent(receipt::Read(sources[1])) &&
                  receipt::RemoveFile(sources[1], *v1, true) == ERROR_FILE_INVALID && fs::exists(links[1]),
                  "equal-length external rewrite still fails strict ChangeTime validation");
        }
    }
    {
        const auto links = make_hard_links(L"hl_unconfirmed", 2);
        check(links.size() == 2, "created two links for unconfirmed mutation");
        if (links.size() == 2) {
            const auto sources = to_strings(links);
            const auto snapshot = receipt::Capture(sources);
            receipt::LinkRebase rebase(snapshot, sources);
            Sleep(25);
            rebase.Begin(sources[0]);
            fs::rename(links[0], root / L"hl_unconfirmed_moved.txt");
            ShellTransferResult unknown;
            unknown.mutated = true;
            unknown.hr = HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE);
            rebase.Finish(sources[0], unknown.sources);
            const auto* v1 = rebase.Find(sources[1]);
            check(v1 && v1->Same(*receipt::Find(snapshot, sources[1])) &&
                  receipt::RemoveFile(sources[1], *v1, true) == ERROR_FILE_INVALID && fs::exists(links[1]),
                  "an unconfirmed mutation never authorizes a new version");
        }
    }
    {
        // 5. Sharing violation on middle link B in [A, B(locked), C]; retry after unlock removes B.
        const auto links = make_hard_links(L"hl_lock", 3);
        check(links.size() == 3, "created 3 hard links for locked-retry check");
        if (links.size() == 3) {
            HANDLE lock_handle = CreateFileW(links[1].c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(lock_handle != INVALID_HANDLE_VALUE, "acquired non-delete-sharing lock on middle hard link");
            if (lock_handle != INVALID_HANDLE_VALUE) {
                OpsManager worker;
                worker.Start([] {}, false);
                OpRequest req;
                req.type = OpType::RealDelete;
                req.sources = to_strings(links);
                req.source_versions = receipt::Capture(req.sources);
                Sleep(25);
                const auto task = worker.Submit(std::move(req));
                const auto final = wait_task(worker, task);
                CloseHandle(lock_handle);
                const bool first_pass_ok = task && final && final->phase == OpPhase::Failed &&
                    final->completed_items == 2 && final->failed_items == 1 && final->failures.size() == 1 &&
                    final->failures.front().source == links[1].wstring() &&
                    !fs::exists(links[0]) && fs::exists(links[1]) && !fs::exists(links[2]);
                if (!first_pass_ok && final) {
                    printf("[INFO] lock completed=%llu failed=%llu hr=%08lx\n", final->completed_items,
                           final->failed_items, static_cast<unsigned long>(final->last_error_hr));
                    for (const auto& f : final->failures) printf("[INFO] %ls %08lx\n", f.source.c_str(), static_cast<unsigned long>(f.hr));
                }
                check(first_pass_ok, "locked middle hard link fails while siblings A and C are deleted");
                const auto spawns = worker.RetryFailedItems(task);
                std::optional<OpStatus> retry_final;
                if (spawns.size() == 1) retry_final = wait_task(worker, spawns.front().task_id);
                worker.Stop();
                check(spawns.size() == 1 && retry_final && retry_final->phase == OpPhase::Completed &&
                      retry_final->completed_items == 1 && retry_final->failed_items == 0 && !fs::exists(links[1]),
                      "retrying failed middle hard link after unlock succeeds with rebased ChangeTime");
            }
        }
    }
    {
        // One success, 64 consecutive sharing failures (the stop threshold)
        // and a final name the worker has not visited yet.
        const auto links = make_hard_links(L"hl_stop", 66);
        check(links.size() == 66, "created hard links for stopped batch retry");
        if (links.size() == 66) {
            std::vector<std::unique_ptr<receipt::File>> locks;
            for (size_t i = 1; i <= 64; ++i)
                locks.push_back(std::make_unique<receipt::File>(links[i].wstring(), GENERIC_READ,
                                                                FILE_SHARE_READ | FILE_SHARE_WRITE));
            check(std::all_of(locks.begin(), locks.end(), [](const auto& lock) { return !!*lock; }),
                  "locked 64 names before submitting the batch");
            OpsManager worker;
            worker.Start([] {}, false);
            OpRequest req;
            req.type = OpType::RealDelete;
            req.sources = to_strings(links);
            req.source_versions = receipt::Capture(req.sources);
            Sleep(25);
            const auto task = worker.Submit(std::move(req));
            const auto final = wait_task(worker, task, 30000);
            locks.clear();
            check(task && final && final->phase == OpPhase::Failed && final->completed_items == 1 &&
                  !fs::exists(links.front()) && fs::exists(links.back()), "batch stops with one success and a pending tail");
            const bool replay = worker.RetryLockedOperation(task, false);
            std::optional<OpStatus> retried;
            const auto start = GetTickCount64();
            while (replay && !retried && GetTickCount64() - start < 15000) {
                for (const auto& done : worker.DrainFinishedTasks()) {
                    if (done.task_id != task) retried = worker.FinalStatus(done.task_id);
                }
                if (!retried) Sleep(5);
            }
            worker.Stop();
            check(replay && retried && retried->phase == OpPhase::Completed && retried->completed_items == 65 &&
                  std::none_of(links.begin(), links.end(), [](const auto& p) { return fs::exists(p); }),
                  "lock replay skips completed name and removes all 64 failed names plus pending tail");
        }
    }
    {
        const auto dir = root / L"case-sensitive";
        fs::create_directory(dir);
        constexpr DWORD access = FILE_WRITE_ATTRIBUTES | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY | FILE_DELETE_CHILD;
        receipt::File directory(dir.wstring(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        struct { DWORD flags; } sensitive{1}; // FILE_CS_FLAG_CASE_SENSITIVE_DIR
        if (directory && SetFileInformationByHandle(directory.Get(), static_cast<FILE_INFO_BY_HANDLE_CLASS>(23),
                                                   &sensitive, sizeof(sensitive))) {
            const auto a = dir / L"a.txt", b = dir / L"A.txt";
            put(a);
            const bool linked = CreateHardLinkW(b.c_str(), a.c_str(), nullptr) != FALSE;
            check(linked, "create two distinct hard links differing only in case");
            if (linked) {
                OpsManager worker;
                worker.Start([] {}, false);
                OpRequest req;
                req.type = OpType::RealDelete;
                req.sources = {a.wstring(), b.wstring()};
                req.source_versions = receipt::Capture(req.sources);
                Sleep(25);
                const auto task = worker.Submit(std::move(req));
                const auto final = wait_task(worker, task);
                worker.Stop();
                check(task && final && final->phase == OpPhase::Completed && final->completed_items == 2 &&
                      !fs::exists(a) && !fs::exists(b), "distinct case-sensitive hard links are both deleted");
            }
        } else {
            printf("[SKIP] Cannot enable per-directory case sensitivity (%lu)\n", GetLastError());
        }
    }
    {
        // 6. Fast path for independent files, duplicate spellings, single-item and empty snapshots.
        const auto indep_a = root / L"indep_a.txt";
        const auto indep_b = root / L"indep_b.txt";
        put(indep_a);
        put(indep_b);
        const std::vector<std::wstring> indep_sources{indep_a.wstring(), indep_b.wstring()};
        const auto indep_snap = receipt::Capture(indep_sources);
        receipt::LinkRebase indep_rebase(indep_snap, indep_sources);
        std::wstring upper_a = indep_a.wstring();
        for (wchar_t& ch : upper_a) ch = static_cast<wchar_t>(towupper(ch));
        const std::vector<std::wstring> dup_sources{indep_a.wstring(), upper_a};
        const auto dup_snap = receipt::Capture(dup_sources);
        receipt::LinkRebase dup_rebase(dup_snap, dup_sources);
        receipt::LinkRebase single_rebase(indep_snap, {indep_a.wstring()});
        receipt::LinkRebase null_rebase({}, indep_sources);
        check(!indep_rebase.Active() &&
              indep_rebase.Find(indep_sources[0]) == receipt::Find(indep_snap, indep_sources[0]) &&
              indep_rebase.Find(indep_sources[1]) == receipt::Find(indep_snap, indep_sources[1]) &&
              !dup_rebase.Active() && !single_rebase.Active() && !null_rebase.Active(),
              "LinkRebase stays inactive on independent files, duplicate path spellings, single source, and null snapshot");
    }
    if (!failures && fs::weakly_canonical(root) == root && root.parent_path() == fs::current_path() / L"bench_data")
        fs::remove_all(root);
    if (failures) wprintf(L"Fixture retained in %s\n", root.c_str());
    return failures ? 1 : 0;
}
