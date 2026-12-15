#include "../ops/ops_manager.h"
#include "../ops/native_delete_stream.h"
#include "../ops/native_recycle.h"
#include "../common/runtime_log.h"
#include "../common/localization.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <objbase.h>
using namespace pulse;
namespace fs = std::filesystem;
namespace {
fs::path held_fixture;
HANDLE held_handle = INVALID_HANDLE_VALUE;
void LockAfterFirstMutation() {
    ops::native_delete::after_mutation = nullptr;
    std::ofstream(held_fixture) << "fixture";
    held_handle = CreateFileW(held_fixture.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
}
}
// Old foreground algorithm, retained only as an A/B and eligibility oracle.
std::vector<ops::native_recycle::QuotaVictim> LegacyQuotaPlan(const std::wstring& bin, uint64_t limit,
    const std::unordered_set<std::wstring>& protected_paths, uint64_t& used) {
    using namespace ops::native_recycle;
    const auto ext = detail::ExtendedPath(bin);
    WIN32_FIND_DATAW data{};
    HANDLE finder = FindFirstFileExW((ext + L"\\$I*").c_str(), FindExInfoBasic, &data,
                                     FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    used = 0;
    if (finder == INVALID_HANDLE_VALUE) return {};
    std::vector<QuotaVictim> candidates;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = data.cFileName;
        if (name.size() < 3 || name[0] != L'$' || (name[1] != L'I' && name[1] != L'i')) continue;
        const auto index = bin + L"\\" + name;
        name[1] = L'R';
        const auto payload = bin + L"\\" + name;
        if (GetFileAttributesW(detail::ExtendedPath(payload).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        recycle::IndexRecord record;
        if (!recycle::ReadIndex(detail::ExtendedPath(index), record)) continue;
        used += (std::min)(record.size, UINT64_MAX - used);
        if (protected_paths.contains(detail::UpperFold(payload))) continue;
        const uint64_t ft = (static_cast<uint64_t>(record.deleted.dwHighDateTime) << 32) | record.deleted.dwLowDateTime;
        candidates.push_back({index, payload, record.size, ft});
    } while (FindNextFileW(finder, &data));
    FindClose(finder);
    if (used <= limit) return {};
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) { return a.deleted_ft < b.deleted_ft; });
    std::vector<QuotaVictim> victims;
    uint64_t planned = 0;
    for (auto& item : candidates) {
        if (planned >= used - limit) break;
        planned += item.size_bytes;
        victims.push_back(std::move(item));
    }
    return victims;
}

bool QuotaScanFixture(const fs::path& root) {
    using namespace ops::native_recycle;
    using Clock = std::chrono::steady_clock;
    constexpr uint32_t count = 12000;
    constexpr uint64_t size = 4096;
    constexpr uint64_t total = size * count;
    const auto bin = root / L"synthetic-bin";
    if (!fs::create_directory(bin)) return false;
    const auto record = [&](const std::wstring& id, const std::wstring& path, uint64_t bytes, DWORD time, bool payload) {
        const auto buf = BuildIndexV2(path, bytes, FILETIME{time, 0x01DC7798});
        std::ofstream idx(bin / (L"$I" + id), std::ios::binary);
        if (buf.empty() || !idx.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size())))
            return false;
        if (!payload) return true;
        std::ofstream item(bin / (L"$R" + id), std::ios::binary);
        return static_cast<bool>(item.put('q'));
    };
    const auto ms = [](auto time) { return std::chrono::duration<double, std::milli>(time).count(); };
    const auto prepare = Clock::now();
    for (DWORD i = 0; i < count; ++i) {
        const auto id = std::to_wstring(i);
        if (!record(id, L"D:\\synthetic-original\\file" + id, size, i + 5, true)) return false;
    }
    if (!record(L"orphan", L"D:\\synthetic-original\\orphan", 8 * size, 1, false) ||
        !record(L"long", L"D:\\" + std::wstring(4000, L'x'), size, count + 6, true)) return false;
    std::ofstream(bin / L"$Ibroken", std::ios::binary).put('x');
    std::ofstream(bin / L"$Rbroken", std::ios::binary).put('x');
    std::ofstream(bin / L"$Runindexed", std::ios::binary).put('x');
    const std::unordered_set<std::wstring> protected_paths{
        detail::UpperFold((bin / L"$R0").wstring()), detail::UpperFold((bin / L"$Rlong").wstring())};
    printf("fixture_pairs=%u declared_live_bytes=%llu create_ms=%.3f\n", count + 1,
           static_cast<unsigned long long>(total + size), ms(Clock::now() - prepare));
    bool all = true;
    for (const auto& [mode, limit] : {std::pair<const char*, uint64_t>{"under", total + 50 * size},
                                      {"over", total - 63 * size},
                                      {"orphan-only-over", total + size}}) {
        const bool above = limit < total + size;
        for (int round = 0; round < 5; ++round) {
            std::vector<QuotaVictim> before, after;
            bool upper = false;
            uint64_t old_used = 0, new_used = 0;
            double old_wall = 0, new_wall = 0;
            for (const bool old : {round % 2 == 0, round % 2 != 0}) {
                const auto start = Clock::now();
                if (old) {
                    before = LegacyQuotaPlan(bin.wstring(), limit, protected_paths, old_used);
                    old_wall = ms(Clock::now() - start);
                } else {
                    after = PlanQuotaCompaction(bin.wstring(), limit, protected_paths, new_used, &upper);
                    new_wall = ms(Clock::now() - start);
                }
            }
            const bool match = old_used == total + size && upper == (std::string_view(mode) == "under") &&
                new_used == (upper ? old_used + 8 * size : old_used) &&
                before.size() == (above ? 64 : 0) &&
                (after.empty() || (after.front().payload_path == (bin / L"$R1").wstring() &&
                    after.back().payload_path == (bin / L"$R64").wstring())) &&
                std::equal(before.begin(), before.end(), after.begin(), after.end(), [](const auto& a, const auto& b) {
                    return a.index_path == b.index_path && a.payload_path == b.payload_path &&
                        a.size_bytes == b.size_bytes && a.deleted_ft == b.deleted_ft;
                });
            printf("[%s] %s %d baseline_ms=%.3f current_ms=%.3f victims=%zu upper_bound=%d\n",
                match ? "PASS" : "FAIL", mode, round + 1, old_wall, new_wall, after.size(), upper);
            all = all && match;
        }
    }
    // Planner is read-only. Delete only this test-owned tree, never any real
    // $Recycle.Bin and never through a reparse point.
    const bool unchanged = std::distance(fs::directory_iterator(bin), fs::directory_iterator{}) == 2 * (count + 1) + 4;
    {
        uint64_t used = 0;
        const auto planned = PlanQuotaCompaction(bin.wstring(), total - 63 * size, protected_paths, used);
        if (!planned.empty() && planned.front().payload_path == (bin / L"$R1").wstring()) {
            const bool overwritten = record(L"1", L"D:\\synthetic-original\\file1", size, count + 99, false);
            std::atomic<bool> stop{false};
            uint64_t files = 0;
            DWORD error = ERROR_SUCCESS;
            const bool protected_stale = overwritten && !detail::PurgeOneVictim(planned.front(), stop, files, error) &&
                files == 0 && error == ERROR_FILE_INVALID && fs::exists(planned.front().payload_path);
            printf("[%s] a changed index invalidates a queued victim before its payload is touched\n",
                   protected_stale ? "PASS" : "FAIL");
            all = all && protected_stale;
        } else {
            printf("[FAIL] no stale-victim fixture was planned\n");
            all = false;
        }
    }
    for (const bool old : {true, false}) {
        const auto source = root / (old ? L"move-a.bin" : L"move-b.bin");
        std::ofstream(source, std::ios::binary).put('t');
        std::atomic<bool> cancelled{false};
        const auto start = Clock::now();
        const auto moved = RecycleItemNative(source.wstring(), total + 50 * size, cancelled, {}, false, bin.wstring());
        const auto mutation = Clock::now();
        const bool transferred = moved.handled && moved.mutated && SUCCEEDED(moved.hr) && !fs::exists(source) &&
            fs::path(moved.recycled_payload).parent_path() == bin && fs::exists(moved.recycled_payload);
        uint64_t used = 0;
        const auto victims = old ? LegacyQuotaPlan(bin.wstring(), total + 50 * size, protected_paths, used)
                                 : PlanQuotaCompaction(bin.wstring(), total + 50 * size, protected_paths, used);
        printf("[%s] synthetic move %s move_ms=%.3f post_move_scan_ms=%.3f\n",
               transferred && victims.empty() ? "PASS" : "FAIL", old ? "baseline" : "current",
               ms(mutation - start), ms(Clock::now() - mutation));
        all = all && transferred && victims.empty();
    }
    {
        QuotaCompactionEvent metrics;
        std::atomic<bool> ready{false};
        detail::BackgroundQuotaCompactor worker(false);
        worker.SetEnabled(true);
        worker.SetObserver([&](const auto& observed) {
            metrics = observed;
            ready.store(true, std::memory_order_release);
        });
        const auto began = Clock::now();
        const bool queued = ScheduleQuotaCompaction(bin.wstring(), total + 50 * size, QuotaClock(), protected_paths, {}, worker);
        const double foreground_ms = ms(Clock::now() - began);
        while (!ready.load(std::memory_order_acquire) && ms(Clock::now() - began) < 15000) Sleep(1);
        worker.Shutdown();
        const bool off_path = queued && ready.load(std::memory_order_acquire) && metrics.used_upper_bound &&
            metrics.victims_removed == 0 && metrics.first_error == ERROR_SUCCESS && !metrics.stopped &&
            static_cast<double>(metrics.plan_ms) > foreground_ms;
        printf("[%s] real synthetic async foreground_enqueue_ms=%.3f background_scan_ms=%llu\n",
               off_path ? "PASS" : "FAIL", foreground_ms, metrics.plan_ms);
        all = all && off_path;
    }
    const auto safe = fs::weakly_canonical(root);
    const auto fixtures = fs::weakly_canonical(fs::current_path() / L"bench_data");
    const bool can_cleanup = safe == root.lexically_normal() && safe.parent_path() == fixtures &&
        (GetFileAttributesW(root.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        safe.filename().wstring().starts_with(L"delete_delivery_") &&
        std::none_of(fs::recursive_directory_iterator(safe), fs::recursive_directory_iterator{}, [](const auto& p) {
            return GetFileAttributesW(p.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT;
        });
    printf("[%s] synthetic entries unchanged; real Recycle Bin never opened\n", unchanged ? "PASS" : "FAIL");
    if (can_cleanup) fs::remove_all(safe);
    return all && unchanged && can_cleanup;
}

bool DuplicateRecycleFixture(ops::OpsManager& manager, const fs::path& root) {
    // Test files only. Do not compact or otherwise clean the real user's bin.
    ops::native_recycle::EnableBackgroundQuotaCompaction(false);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto volume = root.root_path().wstring();
    const auto bin = volume + L"$Recycle.Bin\\" + pulse::CurrentUserSidString();
    const DWORD attributes = GetFileAttributesW(bin.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        GetDriveTypeW(volume.c_str()) != DRIVE_FIXED) {
        printf("[SKIP] this local fixed volume has no initialized current-user recycle folder\n");
        CoUninitialize();
        return false;
    }
    if (!diagnostics::runtime::Initialize(root.wstring(), "duplicate-recycle-qa")) {
        CoUninitialize();
        return false;
    }
    const auto wait = [&](uint64_t id, bool undo) -> std::optional<ops::FinishedTask> {
        const auto begin = GetTickCount64();
        while (GetTickCount64() - begin < 30000) {
            for (auto& done : manager.DrainFinishedTasks())
                if ((!undo && done.task_id == id) || (undo && done.is_undo)) return done;
            Sleep(1);
        }
        return {};
    };
    auto snapshot = [](const fs::path& filepath) {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        if (!GetFileAttributesExW(filepath.c_str(), GetFileExInfoStandard, &d)) throw std::runtime_error("stat");
        return ops::DuplicateCleanupFile{filepath.wstring(),
            (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow,
            (static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime};
    };
    const auto good_keep = root / L"keeper-a.bin", good_extra = root / L"extra-a.bin";
    const auto stale_keep = root / L"keeper-b.bin", stale_extra = root / L"extra-b.bin";
    for (const auto& p : {good_keep, good_extra, stale_keep}) std::ofstream(p, std::ios::binary) << "abc";
    std::ofstream(stale_extra, std::ios::binary) << "xyz"; // identical length/time snapshot is not proof
    ops::OpRequest req;
    req.type = ops::OpType::RecycleDelete;
    req.duplicate_cleanup = true;
    req.sources = {stale_extra.wstring(), good_extra.wstring()};
    req.duplicate_groups = {{snapshot(stale_keep), {snapshot(stale_extra)}},
                            {snapshot(good_keep), {snapshot(good_extra)}}};
    const auto start = GetTickCount64();
    const auto id = manager.Submit(req);
    const auto done = wait(id, false);
    const auto status = manager.FinalStatus(id);
    const bool kept = done && !done->success && done->recycle_refused.empty() &&
        done->moved_sources == std::vector<std::wstring>{good_extra.wstring()} &&
        status && status->completed_items == 1 && status->total_items == 2 && fs::exists(stale_extra) &&
        fs::exists(good_keep) && fs::exists(stale_keep) && !fs::exists(good_extra);
    const bool replay_rejected = manager.RetryFailedItems(id).empty() && !manager.RetryLockedOperation(id, false);
    printf("[%s] guarded actual recycle: only the verified extra was recycled; wall_ms=%llu\n",
           kept && replay_rejected ? "PASS" : "FAIL", GetTickCount64() - start);
    bool recovered = false;
    if (manager.CanUndo()) {
        manager.Undo();
        const auto undone = wait(0, true);
        std::ifstream file(good_extra, std::ios::binary);
        std::string found{std::istreambuf_iterator<char>(file), {}};
        recovered = undone && undone->success && found == "abc";
    }
    printf("[%s] only the fixture's recycled file was restored by Undo\n", recovered ? "PASS" : "FAIL");
    diagnostics::runtime::Shutdown();
    CoUninitialize();
    return kept && replay_rejected && recovered;
}
int wmain(int argc, wchar_t** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const auto root = fs::current_path() / L"bench_data" / (L"delete_delivery_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
    if (fs::exists(root) || !fs::create_directories(root)) return 2;
    if (argc == 2 && wcscmp(argv[1], L"--quota-scan") == 0) {
        const bool ok = QuotaScanFixture(root);
        CoUninitialize();
        return ok ? 0 : 1;
    }
    ops::OpsManager manager;
    manager.SetJournalPath((root / L"journal.json").wstring());
    std::atomic<bool> skip_second{false}, accepted{false};
    std::atomic<uint64_t> skipped_token{0};
    manager.Start([&] {
        if (!skip_second.load()) return;
        manager.AcknowledgeNotify();
        const auto status = manager.Status();
        if (status.completed_items == 1 && status.current_item_token && skip_second.exchange(false)) {
            skipped_token = status.current_item_token;
            accepted = manager.SkipCurrentItem(status.task_id, status.current_item_token);
        }
    }, true);
    if (argc == 2 && wcscmp(argv[1], L"--duplicate-recycle") == 0) {
        const bool ok = DuplicateRecycleFixture(manager, root);
        manager.Stop();
        CoUninitialize();
        return ok ? 0 : 1;
    }
    int failures = 0;
    auto check = [&](bool ok, const char* name) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", name); failures += !ok; };
    auto run = [&](std::vector<std::wstring> sources, bool cancel) {
        ops::OpRequest request; request.type = ops::OpType::RealDelete; request.sources = std::move(sources);
        auto task = manager.Submit(std::move(request));
        if (!task) { check(false, "request accepted"); return task; }
        if (cancel) {
            const auto wait = GetTickCount64();
            while (manager.Status().task_id != task && GetTickCount64() - wait < 5000) Sleep(1);
            manager.CancelCurrent();
        }
        const auto begin = GetTickCount64();
        while (!manager.FinalStatus(task) && GetTickCount64() - begin < 30000) Sleep(1);
        check(manager.FinalStatus(task).has_value(), "request terminates");
        return task;
    };
    auto file = root / L"file"; std::ofstream(file) << "fixture";
    run({file.wstring()}, false); check(!fs::exists(file), "ordinary file success");
    std::vector<std::wstring> selection;
    for (int i = 0; i < 70; ++i) {
        const auto path = root / (L"selected-" + std::to_wstring(i));
        std::ofstream(path) << i;
        selection.push_back(path.wstring());
    }
    skip_second = true;
    const auto batch = run(selection, false);
    skip_second = false;
    const auto final = manager.FinalStatus(batch);
    bool matching = true;
    for (size_t i = 0; i < selection.size(); ++i)
        matching &= fs::exists(selection[i]) == (i == 1);
    check(accepted && matching && final && final->completed_items == 69 && !final->current_item_token &&
        !manager.SkipCurrentItem(batch, skipped_token), "bulk delete skips only the announced second item and retires its token");
    auto tree = root / L"tree"; fs::create_directories(tree / L"child");
    std::ofstream(tree / L"child" / L"file") << "fixture";
    const auto overlap = run({(tree / L"child").wstring(), tree.wstring(), tree.wstring()}, false);
    auto overlap_status = manager.FinalStatus(overlap);
    check(overlap_status && overlap_status->phase == ops::OpPhase::Completed && overlap_status->failed_items == 0,
          "descendant ancestor duplicate finishes without failures");
    check(!fs::exists(tree), "overlapping and duplicate roots");
    fs::create_directories(tree / L"child");
    std::ofstream(tree / L"child" / L"file") << "fixture";
    const auto ancestor_first = run({tree.wstring(), (tree / L"child").wstring()}, false);
    const auto ancestor_status = manager.FinalStatus(ancestor_first);
    check(ancestor_status && ancestor_status->phase == ops::OpPhase::Completed && ancestor_status->failed_items == 0,
          "ancestor descendant finishes without failures");
    fs::create_directory(tree);
    for (int i = 0; i < 100; ++i) std::ofstream(tree / (L"a" + std::to_wstring(i))) << "fixture";
    auto held = tree / L"zzheld";
    held_fixture = held;
    ops::native_delete::after_mutation = LockAfterFirstMutation;
    const auto failed = run({tree.wstring()}, false);
    bool refreshed = false;
    for (const auto& completion : manager.DrainCompletions()) refreshed |= completion.task_id == failed && completion.refresh_only;
    check(refreshed && fs::exists(held), "partial deletion publishes refresh only");
    check(manager.RetryFailedItems(failed).empty() && !manager.RetryLockedOperation(failed, false), "partial root is not registered for replay");
    if (held_handle != INVALID_HANDLE_VALUE) CloseHandle(held_handle);
    run({tree.wstring()}, false);
    fs::create_directory(tree);
    for (int i = 0; i < 10000; ++i) std::ofstream(tree / (L"f" + std::to_wstring(i)));
    run({tree.wstring()}, true);
    check(fs::exists(tree), "cancel preserves unfinished root");
    if (argc > 1) {
        run({tree.wstring()}, false); fs::create_directory(tree);
        for (int i = 0; i < 10000; ++i) std::ofstream(tree / (L"f" + std::to_wstring(i)));
        ops::OpRequest req; req.type = ops::OpType::RealDelete; req.sources = {tree.wstring()};
        const auto start = GetTickCount64(); auto id = manager.Submit(req); ULONGLONG first = 0;
        check(id != 0, "benchmark request accepted");
        while (id && !manager.FinalStatus(id) && GetTickCount64() - start < 120000) {
            if (!first && !fs::exists(tree / L"f0")) first = GetTickCount64() - start;
            Sleep(1);
        }
        printf("wide10000 first_observed_mutation_ms=%llu total_ms=%llu\n", first, GetTickCount64() - start);
    }
    manager.Stop();
    // Cleanup is restricted to the unique directory successfully created above.
    fs::remove_all(root);
    CoUninitialize();
    return failures ? 1 : 0;
}
