#include "../app/folder_sizes.h"
#include "../app/folder_size_label.h"
#include "../app/folder_size_store.h"
#include "../index/index_feed.h"
#include "../index/network_share_path.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
using namespace pulse::app;
namespace {
unsigned checks = 0, failures = 0;
void Check(bool ok, const char* message) {
    ++checks; if (!ok) ++failures;
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", message); std::fflush(stdout);
}
bool Wait(const std::function<bool()>& fn, DWORD ms = 10000) {
    const auto end = GetTickCount64() + ms;
    do { if (fn()) return true; Sleep(2); } while (GetTickCount64() < end);
    return fn();
}
void File(const fs::path& path, size_t bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << std::string(bytes, 'x');
    if (!out) throw std::runtime_error("fixture creation failed");
}
bool Exact(FolderSizes& sizes, const fs::path& path, uint64_t bytes) {
    const auto value = sizes.Get(path.wstring());
    return value.has_value && value.bytes == bytes && !value.partial && value.state == FolderSizeState::Ready;
}
// Run from a disposable mapped working directory. Compare both spellings of
// the same fixture without creating or disconnecting any mappings in the test.
void MappedRows(const fs::path& root) {
    const fs::path parent = root / L"[日本語] 测试目录";
    const auto drive = parent.root_path().wstring();
    const auto empty = (parent / L"empty").wstring(), full = (parent / L"full").wstring();
    const auto nearby = (parent / L"next").wstring(), sorted = (parent / L"sort-only").wstring();
    const auto extended = L"\\\\?\\" + full;
    for (const auto& dir : {empty, full, nearby, sorted}) fs::create_directories(dir);
    File(fs::path(full) / L"item", 321);
    File(fs::path(nearby) / L"item", 456);
    const auto direct = pulse::index::network_share::ResolveSharePath(full);
    if (direct.empty()) throw std::runtime_error("expected a Windows SMB mapping");
    FolderSizes control;
    control.SetIndexEnabled(false);
    control.Sync({{direct}}, {});
    Check(Wait([&] { return Exact(control, direct, 321); }), "UNC control reads the same folder");
    control.Stop();
    FolderSizePaths paths;
    Check(!paths.CanAutoSize(drive, true) && !paths.CanAutoSize(L"\\\\?\\" + drive, true) &&
          !paths.CanAutoSize(L"\\\\.\\" + full, true) && !paths.CanAutoSize(extended, false) &&
          paths.CanAutoSize(full, true) && paths.CanAutoSize(extended, true),
          "mapped roots, device paths and sort-only rows stay manual, visible children are eligible");
    FolderSizes sizes;
    sizes.Sync({{empty, false}, {extended, true, false}}, {parent.wstring()});
    sizes.Probe({empty, extended, drive});
    Check(Wait([&] { return FolderLooksEmpty(sizes.Content(empty), true, true) &&
        (sizes.Content(full) & FolderContentVisible); }), "mapped emptiness works even with automatic sizes off");
    Check(!sizes.ReadStats().jobs_started && !sizes.Content(drive), "no walk for manual or sort-only rows or root probe");
    sizes.Sync({{empty}, {extended}, {nearby, true, false, true}, {sorted, true, false}}, {parent.wstring()});
    Check(Wait([&] { return Exact(sizes, empty, 0) && Exact(sizes, full, 321) && Exact(sizes, nearby, 456); }),
          "mapped visible and adjacent sizes arrive without clicking");
    const auto stats = sizes.ReadStats();
    std::printf("[MAPPED] jobs=%llu complete=%llu index=%llu watches=%llu\n",
        stats.jobs_started, stats.jobs_completed, stats.index_queries, stats.active_watches);
    Check(stats.jobs_started == 3 && !stats.index_queries && !stats.active_watches && !sizes.Get(sorted).has_value,
          "mapped folders skip local indexes, watches and offscreen sort walks");
    Check(PresentFolderSize(sizes.Get(empty), sizes.GetWork(empty), true).text == L"0 B" &&
          PresentFolderSize(sizes.Get(full), sizes.GetWork(full), true).text == L"321 B",
          "mapped size cells publish numeric labels, including zero");
    sizes.Stop();
}
// Opt-in SMB benchmark; fixtures stay under the test working directory.
void NetworkScroll(const fs::path& root, bool mapped) {
    const auto local = root.wstring();
    const char* label = mapped ? "MAPPED" : "UNC";
    const fs::path network = mapped ? root : fs::path(L"\\\\localhost\\" + local.substr(0, 1) + L"$" + local.substr(2));
    std::vector<std::wstring> paths;
    for (int i = 0; i < 120; ++i) {
        const auto name = std::to_wstring(i);
        fs::create_directories(root / name);
        if (i) File(root / name / L"sample", 123);
        paths.push_back((network / name).wstring());
    }
    FolderSizes sizes;
    sizes.SetIndexEnabled(false);
    std::vector<double> samples;
    unsigned ready = 0, probed = 0, prefetched = 0, pages = 0;
    for (int i = 0; i < 120; i += 6) {
        std::vector<FolderSizeRequest> rows;
        std::vector<std::wstring> probes;
        for (int j = i; j < i + 6; ++j) {
            if (sizes.Get(paths[j]).has_value) ++prefetched;
            rows.push_back({paths[j]});
            probes.push_back(paths[j]);
        }
        for (int j = i + 6; j < (std::min)(120, i + 12); ++j) rows.push_back({paths[j], true, false, true});
        for (int j = i - 1; j >= (std::max)(0, i - 6); --j) rows.push_back({paths[j], true, false, true});
        const auto start = std::chrono::steady_clock::now();
        sizes.Sync(std::move(rows), {});
        sizes.Probe(std::move(probes));
        samples.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
        std::this_thread::sleep_until(start + std::chrono::milliseconds(35));
        const auto previous = ready;
        for (int j = i; j < i + 6; ++j) {
            const auto cell = PresentFolderSize(sizes.Get(paths[j]), sizes.GetWork(paths[j]), true);
            if (!cell.text.empty() && Exact(sizes, paths[j], j ? 123 : 0)) ++ready;
            if (sizes.Content(paths[j]) & FolderContentKnown) ++probed;
        }
        if (ready > previous) ++pages;
    }
    std::printf("[%s] ready=%u/120 probes=%u/120 prefetched=%u/114 pages=%u/20\n", label,
        ready, probed, prefetched, pages);
    sizes.Sync({}, {});
    sizes.Probe({});
    std::sort(samples.begin(), samples.end());
    const auto before = sizes.ReadStats();
    std::printf("[%s] jobs=%llu entries=%llu submit_p95_us=%.1f max_us=%.1f\n", label,
        before.jobs_started, before.entries_scanned, samples[18], samples.back());
    Check(pages >= 10 && ready >= 60, "sizes arrive during continuous scrolling");
    Check(probed >= 60, "visible rows get shallow probes during scrolling");
    Check(prefetched > 0, "adjacent rows are already sized before entering view");
    const auto start = GetTickCount64();
    sizes.Sync({{paths[0]}, {paths[1]}}, {});
    sizes.Probe({paths[0], paths[1]});
    Check(Wait([&] { return FolderLooksEmpty(sizes.Content(paths[0]), true, true); }),
          "empty row confirmed while waiting for sizes");
    const auto empty_ms = GetTickCount64() - start;
    Check(Exact(sizes, paths[0], 0), "return scroll reuses the empty folder total");
    // Repaint and move the viewport by one row without resetting retained rows.
    sizes.Sync({{paths[0]}, {paths[1]}, {paths[3]}}, {});
    sizes.Probe({paths[0], paths[1], paths[3]});
    Check(Wait([&] { return Exact(sizes, paths[1], 123) && Exact(sizes, paths[0], 0); }),
          "stable rows complete automatically");
    std::printf("[%s] empty_ms=%llu stable_ms=%llu\n", label, empty_ms, GetTickCount64() - start);
    sizes.Sync({}, {});
    sizes.Sync({{paths[1]}}, {});
    Check(Exact(sizes, paths[1], 123), "returning row immediately shows cached total");
    sizes.Sync({{paths[2], false}}, {});
    sizes.Calculate(paths[2]);
    Check(Wait([&] { return sizes.ReadStats().jobs_completed > before.jobs_completed && Exact(sizes, paths[2], 123); }),
          "manual click recalculates a cached total");
    sizes.Stop();

    // Force the production continuation path with a reduced entry budget.
    // Each directory needs more than one 1024-entry slice even on a fast host.
    for (int i = 4; i < 7; ++i)
        for (int j = 0; j < 300; ++j)
            fs::create_directory(root / std::to_wstring(i) / std::to_wstring(j));
    FolderSizes busy;
    busy.SetIndexEnabled(false);
    busy.SetAutomaticBudget(1, 0);
    const auto large_start = GetTickCount64();
    busy.Sync({{paths[4]}, {paths[5]}, {paths[6]}, {paths[7], false}}, {});
    // The first slice may finish after opening the handle, before reading
    // any entries. Two other rows reaching budget says nothing about row 4.
    Check(Wait([&] { return busy.ReadStats().deferred_jobs == 3; }), "all three network scans enter paced continuation");
    Check(busy.GetWork(paths[4]).entries && busy.GetWork(paths[5]).entries && busy.GetWork(paths[6]).entries,
          "each paced scan publishes partial progress");
    const auto cancels = busy.ReadStats().jobs_cancelled;
    busy.Sync({{paths[8]}, {paths[9]}, {paths[4], true, false, true}, {paths[5], true, false, true},
               {paths[6], true, false, true}, {paths[7], false}}, {});
    Check(Wait([&] { return Exact(busy, paths[8], 123) && Exact(busy, paths[9], 123); }, 1000),
          "newly visible rows finish ahead of adjacent large walks");
    busy.Sync({{paths[4]}, {paths[5]}, {paths[6]}, {paths[7], false}}, {});
    Check(busy.ReadStats().jobs_cancelled == cancels && busy.GetWork(paths[4]).entries > 0,
          "reverse scroll retains partial progress without restarting the walk");
    busy.Calculate(paths[7]);
    Check(Wait([&] { return Exact(busy, paths[7], 123); }, 1000), "click finishes beside paced walks");
    Check(Wait([&] { return Exact(busy, paths[4], 123) && Exact(busy, paths[5], 123) &&
                            Exact(busy, paths[6], 123); }, 30000), "all queued network rows eventually finish");
    const auto totals = busy.ReadStats();
    std::printf("[%s] large_ms=%llu rotations=%llu jobs=%llu completed=%llu cancelled=%llu entries=%llu\n", label,
        GetTickCount64() - large_start, totals.network_rotations, totals.jobs_started,
        totals.jobs_completed, totals.jobs_cancelled, totals.entries_scanned);
    Check(totals.network_rotations > 0, "parked network walks share occupied automatic slots");
    Check(totals.jobs_started == 6 && totals.jobs_completed == 6 && !totals.jobs_cancelled &&
          totals.entries_scanned == 906, "scrolling and manual work retain all three walks without rescanning");
    busy.Stop();

    // Fill the ordinary parking slots too. The newly visible row should
    // not have to wait for any of the six adjacent large walks to finish.
    for (int i = 10; i < 13; ++i)
        for (int j = 0; j < 300; ++j)
            fs::create_directory(root / std::to_wstring(i) / std::to_wstring(j));
    FolderSizes saturated;
    saturated.SetIndexEnabled(false);
    saturated.SetAutomaticBudget(1, 0);
    std::vector<FolderSizeRequest> requests;
    for (int i : {4, 5, 6, 10, 11, 12}) requests.push_back({paths[i]});
    saturated.Sync(requests, {});
    Check(Wait([&] { return saturated.ReadStats().deferred_jobs >= 6; }),
          "all six network walks occupy the two running and four parked slots");
    for (auto& row : requests) { row.visible = false; row.nearby = true; }
    requests.insert(requests.begin(), FolderSizeRequest{paths[9]});
    saturated.Sync(std::move(requests), {});
    Check(Wait([&] { return Exact(saturated, paths[9], 123); }, 1000) &&
          saturated.ReadStats().jobs_completed == 1 && !saturated.ReadStats().jobs_cancelled,
          "a new visible row can finish first even when all parking slots are full");
    saturated.Stop();
}

// Separate the UI-thread cost of submitting an unchanged viewport from disk
// enumeration. Transfer ownership as FillFolderSizes does; prepare rows before timing.
void SyncHot(const fs::path& fixture) {
    const auto volume = fixture.root_path().wstring();
    for (unsigned count : {1u, 32u, 2048u}) {
        FolderSizes sizes;
        sizes.SetIndexEnabled(false);
        std::vector<FolderSizeRequest> rows;
        for (unsigned i = 0; i < count; ++i)
            rows.push_back({volume + L"Pulse-view-submit-benchmark-" + std::to_wstring(i), true, false});
        std::vector<double> samples;
        sizes.Sync(rows, {volume});
        for (unsigned n = 0; n < 60; ++n) {
            auto input = rows;
            std::vector<std::wstring> roots{volume};
            const auto start = std::chrono::steady_clock::now();
            sizes.Sync(std::move(input), std::move(roots));
            const auto elapsed = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now()-start);
            samples.push_back(elapsed.count());
        }
        std::sort(samples.begin(), samples.end());
        std::printf("[SYNC] rows=%u n=60 median_us=%.3f p95_us=%.3f\n", count,
                    (samples[29]+samples[30])/2, samples[56]);
        Check(sizes.ReadStats().jobs_started == 0, "unchanged sort-only drive children did not walk the disk");
    }
    const auto a = fixture / L"a", b = fixture / L"b";
    fs::create_directories(a); fs::create_directories(b);
    File(a / L"data", 17); File(b / L"data", 31);
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    sizes.Sync({{a.wstring(), false}}, {});
    sizes.Sync({{a.wstring(), true}}, {});
    Check(Wait([&] { return Exact(sizes, a, 17); }), "changing only automatic starts the real scan");
    sizes.Sync({{b.wstring(), true}}, {});
    Check(Wait([&] { return Exact(sizes, b, 31); }), "same row count, changed path publishes the other folder");
    sizes.Sync({{b.wstring(), true}}, {fixture.wstring()});
    Check(Wait([&] { return sizes.ReadStats().active_watches != 0; }), "root-only change arms the watcher");
    // ResumeVolume replays canonical rows; exercise a byte-identical replay.
    sizes.Sync({{folder_size::Key(b.wstring()), true}}, {folder_size::Key(fixture.wstring())});
    auto drained = sizes.SuspendVolume(volume);
    Check(drained.valid() && drained.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
          "suspension drained the active watcher");
    File(b / L"data", 43);
    sizes.ResumeVolume(volume);
    Check(Wait([&] { return Exact(sizes, b, 43) && sizes.Get(b.wstring()).verified; }),
          "resume replays even identical viewport and restores current bytes and watch");
    const auto previous_cwd = fs::current_path();
    const std::wstring relative = L"relative-row";
    for (const auto& base : {a, b}) fs::create_directories(base / relative);
    File(a / relative / L"data", 19); File(b / relative / L"data", 53);
    FolderSizes relative_sizes; relative_sizes.SetIndexEnabled(false);
    fs::current_path(a); relative_sizes.Sync({{relative}}, {});
    Check(Wait([&] { return Exact(relative_sizes, a / relative, 19); }), "relative input resolves at the initial cwd");
    fs::current_path(b); relative_sizes.Sync({{relative}}, {});
    Check(Wait([&] { return Exact(relative_sizes, b / relative, 53); }), "same relative spelling resolves again after cwd change");
    fs::current_path(previous_cwd);
}
void Navigation(const fs::path& root) {
    const auto path = root / L"watched";
    fs::create_directories(path);
    File(path / L"one.bin", 137);
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    sizes.Sync({{path.wstring()}}, {path.wstring()});
    Check(Wait([&] { return Exact(sizes, path, 137) && sizes.Get(path.wstring()).verified; }), "initial watched exact result");
    Sleep(250);
    const auto before = sizes.ReadStats();
    double slowest = 0;
    for (unsigned i = 0; i < 20; ++i) {
        // The UI emits an empty subscription during loading/Up, then requests the row again.
        sizes.Sync({}, {});
        const auto start = std::chrono::steady_clock::now();
        sizes.Sync({{path.wstring()}}, {path.wstring()});
        const auto value = sizes.Get(path.wstring());
        slowest = (std::max)(slowest, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        Check(value.bytes == 137 && value.state == FolderSizeState::Ready && value.verified,
              "Up/Back returns stable verified published value immediately");
        Sleep(5);
    }
    Sleep(250);
    const auto after = sizes.ReadStats();
    Check(after.jobs_started == before.jobs_started && after.entries_scanned == before.entries_scanned,
          "20 hot navigation cycles cause zero new scans and zero enumerated entries");
    std::printf("[METRIC] hot_return_max_ms=%.3f jobs_delta=%llu entries_delta=%llu watches=%llu\n", slowest,
        after.jobs_started - before.jobs_started, after.entries_scanned - before.entries_scanned, after.active_watches);
    File(path / L"one.bin", 593);
    Check(Wait([&] { return Exact(sizes, path, 593); }), "real filesystem modification still updates published total");
    sizes.Stop();
}
void AutomaticBudget(const fs::path& path, uint64_t total, const fs::path& scratch) {
    uint64_t single_pass_entries = 0;
    {
        // A tree beyond the old 20,000-entry / 500 ms limit now finishes on
        // its own instead of stopping at "—" until clicked.
        FolderSizes automatic; automatic.SetIndexEnabled(false);
        const auto start = GetTickCount64();
        automatic.Sync({{path.wstring()}}, {});
        const bool finished = Wait([&] { return Exact(automatic, path, total); }, 30000);
        const auto stats = automatic.ReadStats();
        single_pass_entries = stats.entries_scanned;
        std::printf("[BUDGET] automatic_finished=%d ms=%llu entries=%llu deferred_jobs=%llu\n", finished,
            GetTickCount64() - start, stats.entries_scanned, stats.deferred_jobs);
        Check(finished && stats.deferred_jobs == 0, "large automatic scan finishes with the exact total without a click");
        automatic.Stop();
    }
    {
        // Small rows are not held up behind a large automatic walk.
        const auto small = scratch / L"small_beside_bulk";
        fs::create_directories(small); File(small / L"s.bin", 29);
        FolderSizes sizes; sizes.SetIndexEnabled(false);
        sizes.SetScanPacing(0); // old cadence, so the large walk is still running
        sizes.Sync({{path.wstring()}}, {});
        Check(Wait([&] { return sizes.GetWork(path.wstring()).Running(); }, 5000), "large automatic walk started");
        const auto start = GetTickCount64();
        sizes.Sync({{path.wstring()}, {small.wstring()}}, {});
        const bool small_done = Wait([&] { return Exact(sizes, small, 29); }, 5000);
        const auto small_ms = GetTickCount64() - start;
        std::printf("[METRIC] small_beside_large_ms=%llu\n", small_ms);
        Check(small_done && small_ms < 1000, "a small row finishes while a large automatic walk is still running");
        Check(Wait([&] { return Exact(sizes, path, total); }, 30000), "the large walk still completes afterwards");
        sizes.Stop();
    }
    FolderSizes automatic; automatic.SetIndexEnabled(false);
    automatic.SetAutomaticBudget(5000, 0);
    automatic.Sync({{path.wstring()}}, {});
    Check(Wait([&] { return automatic.ReadStats().deferred_jobs > 0; }),
          "the large automatic walk crosses its configured budget");
    Check(!automatic.Get(path.wstring()).has_value, "budget exhaustion does not publish a subtotal as the folder size");
    Check(Wait([&] { return Exact(automatic, path, total); }, 30000), "visible over-budget walk finishes without a click");
    const auto stats = automatic.ReadStats();
    Check(stats.jobs_started == 1 && stats.deferred_jobs == 1 && stats.entries_scanned == single_pass_entries,
          "continuations retain traversal state and enumerate the same number of entries as a single pass");
    automatic.Stop();
}
void BudgetContinuation(const fs::path& root) {
    const auto large = root / L"large", small = root / L"small";
    fs::create_directories(small); File(small / L"s", 31);
    constexpr unsigned branches = 16, files = 256;
    constexpr uint64_t bytes = branches * files * 7, entries = branches * (files + 1);
    for (unsigned d = 0; d < branches; ++d) {
        const auto dir = large / std::to_wstring(d);
        fs::create_directories(dir); File(dir / L"seed", 7);
        for (unsigned i = 1; i < files; ++i)
            if (!CreateHardLinkW((dir / std::to_wstring(i)).c_str(), (dir / L"seed").c_str(), nullptr))
                throw std::runtime_error("continuation hard-link fixture failed");
    }
    const auto path = large.wstring();
    const auto limited = [](FolderSizes& sizes) { sizes.SetIndexEnabled(false); sizes.SetAutomaticBudget(1, 0); };
    const auto crossed = [](FolderSizes& sizes) { return Wait([&] { return sizes.ReadStats().deferred_jobs != 0; }); };
    {
        FolderSizes sizes; limited(sizes);
        sizes.Sync({{path}}, {});
        Check(crossed(sizes) && !sizes.Get(path).has_value, "over-budget cursor does not publish a subtotal");
        sizes.Sync({{small.wstring()}, {path}}, {});
        Check(Wait([&] { return Exact(sizes, small, 31); }, 1500) && !sizes.Get(path).has_value,
              "new foreground row publishes before the budgeted walk completes");
        Check(Wait([&] { return Exact(sizes, large, bytes); }, 12000), "automatic continuation reaches independent byte total");
        const auto s = sizes.ReadStats();
        std::printf("[CONTINUATION] started=%llu completed=%llu entries=%llu expected=%llu budgeted=%llu\n",
            s.jobs_started, s.jobs_completed, s.entries_scanned, entries + 1, s.deferred_jobs);
        Check(s.jobs_started == 2 && s.jobs_completed == 2 && s.entries_scanned == entries + 1 && s.deferred_jobs == 1,
              "every directory entry is counted once across budget boundaries");
    }
    {
        FolderSizes sizes; limited(sizes);
        sizes.Sync({{path}}, {}); Check(crossed(sizes), "cancellation fixture crosses the budget");
        sizes.Cancel(path);
        Sleep(400);
        Check(!sizes.Get(path).has_value && sizes.GetWork(path).activity == FolderSizeActivity::Cancelled &&
              sizes.ReadStats().jobs_completed == 0 && sizes.ReadStats().jobs_started == 1,
              "a cancelled continuation neither publishes nor restarts");
    }
    {
        FolderSizes sizes; limited(sizes);
        sizes.Sync({{path}}, {}); Check(crossed(sizes), "disable fixture crosses the budget");
        sizes.Sync({{path, false}}, {});
        const auto paused = sizes.ReadStats();
        Sleep(400);
        const auto after = sizes.ReadStats();
        Check(!sizes.Get(path).has_value && !sizes.GetWork(path).Running() &&
              after.entries_scanned == paused.entries_scanned && after.jobs_completed == 0,
              "disabling automatic calculation stops an already budgeted cursor");
    }
    {
        FolderSizes sizes; limited(sizes);
        sizes.Sync({{path}}, {}); Check(crossed(sizes), "volume drain fixture crosses the budget");
        auto drained = sizes.SuspendVolume(large.root_path().wstring());
        Check(drained.valid() && drained.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
              "volume suspension drains a parked cursor");
        const auto paused = sizes.ReadStats();
        Sleep(400);
        Check(!sizes.Get(path).has_value && sizes.ReadStats().entries_scanned == paused.entries_scanned,
              "volume suspension admits no continuation or stale result");
    }
    {
        FolderSizes sizes; limited(sizes);
        sizes.Sync({{path, true, false}}, {});
        Check(Wait([&] { return sizes.GetWork(path).activity == FolderSizeActivity::Deferred; }),
              "sort-only over-budget row releases its traversal");
        const auto before = sizes.ReadStats();
        Sleep(400);
        Check(!sizes.Get(path).has_value && sizes.ReadStats().entries_scanned == before.entries_scanned,
              "sort-only row does not continue reading the tree in the background");
        sizes.Sync({{path}}, {});
        Check(Wait([&] { return Exact(sizes, large, bytes); }, 12000), "becoming visible admits the deferred sort row");
    }
    {
        // Saturate the four active and four ordinary parked slots with work
        // that cannot finish in one entry-limited slice. A new visible row
        // must not wait for all these budgets to be repaid.
        FolderSizes sizes; limited(sizes);
        std::vector<FolderSizeRequest> rows;
        for (unsigned n = 0; n < 8; ++n) {
            const auto dir = root / (L"wide" + std::to_wstring(n));
            fs::create_directories(dir);
            for (unsigned group = 0; group < 3; ++group) {
                const auto branch = dir / std::to_wstring(group);
                fs::create_directory(branch); File(branch / L"seed", 3);
                for (unsigned i = 1; i < 800; ++i)
                    if (!CreateHardLinkW((branch / std::to_wstring(i)).c_str(), (branch / L"seed").c_str(), nullptr))
                        throw std::runtime_error("parking saturation fixture failed");
            }
            rows.push_back({dir.wstring()});
        }
        sizes.Sync(rows, {});
        Check(Wait([&] { return sizes.ReadStats().deferred_jobs >= rows.size(); }, 6000), "all eight live rows cross budget");
        const auto before = sizes.ReadStats();
        rows.insert(rows.begin(), {small.wstring()});
        sizes.Sync(rows, {});
        const bool ready = Wait([&] { return Exact(sizes, small, 31); }, 2000);
        const auto after = sizes.ReadStats();
        Check(ready && before.jobs_completed == 0 && after.jobs_completed == 1 && after.jobs_started == 9,
              "a new foreground row completes ahead of saturated budgeted cursors");
    }
}
// A folder written to during its walk used to restart on every change and
// never finish. The walk now completes, and the total catches up afterwards.
void BusyFolder(const fs::path& path, uint64_t total) {
    const auto noisy = path / L"noisy.log";
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    sizes.SetScanPacing(0); // a walk long enough to see several change notifications
    sizes.Sync({{path.wstring()}}, {path.wstring()});
    Check(Wait([&] { return sizes.GetWork(path.wstring()).Running(); }, 5000), "busy-folder walk started");
    size_t written = 0;
    bool got_value = false;
    const auto end = GetTickCount64() + 15000;
    while (GetTickCount64() < end) {
        File(noisy, ++written % 7 + 1);
        Sleep(20);
        if (sizes.Get(path.wstring()).has_value) { got_value = true; break; }
    }
    std::printf("[METRIC] busy_folder_writes_before_value=%zu\n", written);
    Check(got_value, "a folder that keeps changing still gets a total while it changes");
    File(noisy, 5);
    Check(Wait([&] { return Exact(sizes, path, total + 5); }, 20000), "after the writes stop the total matches the folder exactly");
    sizes.Stop();
    fs::remove(noisy);
}
void StableManualAndBudget(const fs::path& root) {
    const auto path = root / L"bulk"; fs::create_directories(path);
    File(path / L"seed.bin", 13);
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    sizes.SetScanPacing(0); // keep the manual walk in flight long enough to observe and cancel
    sizes.Sync({{path.wstring()}}, {});
    Check(Wait([&] { return Exact(sizes, path, 13); }), "seed result for stable refresh");
    for (unsigned d = 0; d < 24; ++d) {
        const auto dir = path / std::to_wstring(d); fs::create_directories(dir);
        // Exercise logical per-entry counting without 24,576 payload writes.
        // NTFS permits 1,024 names per file: one seed and 1,023 hard links.
        File(dir / L"0.bin", 13);
        for (unsigned f = 1; f < 1024; ++f)
            if (!CreateHardLinkW((dir / (std::to_wstring(f) + L".bin")).c_str(), (dir / L"0.bin").c_str(), nullptr))
                throw std::runtime_error("bulk hard-link fixture creation failed");
    }
    const uint64_t total = 13 + uint64_t{24} * 1024 * 13;
    sizes.Calculate(path.wstring());
    Check(sizes.Get(path.wstring()).bytes == 13, "starting manual refresh does not erase the old published bytes");
    Check(Wait([&] { return sizes.GetWork(path.wstring()).entries > 0 || !sizes.GetWork(path.wstring()).Running(); }),
          "manual scan makes progress");
    const auto work = sizes.GetWork(path.wstring());
    Check(work.Running() && work.entries > 0 && sizes.Get(path.wstring()).bytes == 13,
          "in-flight subtotal stays separate from published result");
    sizes.Cancel(path.wstring());
    const auto cancelled_jobs = sizes.ReadStats().jobs_started;
    Sleep(250);
    Check(sizes.Get(path.wstring()).bytes == 13 && sizes.GetWork(path.wstring()).activity == FolderSizeActivity::Cancelled,
          "explicit cancellation retains previous result and exposes cancelled work state");
    Check(sizes.ReadStats().jobs_started == cancelled_jobs, "cancelled manual work is not automatically restarted");
    sizes.Calculate(path.wstring());
    sizes.Sync({}, {});
    Check(Wait([&] { return Exact(sizes, path, total); }, 30000), "explicit calculation finishes offscreen and publishes once complete");
    sizes.Sync({{path.wstring()}}, {});
    Check(Exact(sizes, path, total), "offscreen completed result is reused on return");
    sizes.Stop();
    AutomaticBudget(path, total, root);
    BusyFolder(path, total);
}
void FailureAndPersistence(const fs::path& root) {
    const auto path = root / L"partial", offline = path / L"offline";
    fs::create_directories(offline); File(path / L"one.bin", 17); File(offline / L"two.bin", 91);
    Check(SetFileAttributesW(offline.c_str(), FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE) != FALSE,
          "offline fixture created without changing user folders");
    const auto cache = (root / L"results.json").wstring();
    FolderSizes sizes; sizes.SetIndexEnabled(false); sizes.SetCachePath([cache] { return cache; });
    sizes.Sync({{path.wstring()}}, {});
    Check(Wait([&] { return sizes.Get(path.wstring()).state == FolderSizeState::Partial; }), "partial result reaches a terminal state");
    const auto value = sizes.Get(path.wstring());
    Check(value.bytes == 17 && value.skipped == 1 && (value.issues & SizeOffline), "partial result includes skipped-directory reason and count");
    const auto count = sizes.ReadStats().jobs_started;
    for (unsigned i = 0; i < 20; ++i) { sizes.Sync({}, {}); sizes.Sync({{path.wstring()}}, {}); }
    Sleep(250);
    Check(sizes.ReadStats().jobs_started == count && sizes.Get(path.wstring()).bytes == 17,
          "failed coverage does not cause a retry loop on navigation");
    sizes.Stop();
    const auto saved = folder_size::ReadValues(cache);
    std::printf("[PERSISTENCE] saved_records=%zu saved_bytes=%llu saved_partial=%d saved_skipped=%llu saved_issues=%u\n",
        saved.size(), saved.empty() ? 0 : saved.front().second.bytes,
        saved.empty() ? 0 : saved.front().second.partial, saved.empty() ? 0 : saved.front().second.skipped,
        saved.empty() ? 0 : saved.front().second.issues);
    FolderSizes restored; restored.SetIndexEnabled(false); restored.SetCachePath([cache] { return cache; });
    restored.Sync({{path.wstring(), false}}, {});
    const bool loaded = Wait([&] { return restored.Get(path.wstring()).has_value; });
    const auto recovered = restored.Get(path.wstring());
    const auto started = restored.ReadStats().jobs_started;
    const bool retained = loaded && recovered.bytes == 17 && recovered.partial && recovered.skipped == 1 &&
        (recovered.issues & SizeOffline) && started == 0;
    if (!retained) std::printf("[PERSISTENCE-FAIL] loaded=%d bytes=%llu partial=%d skipped=%llu issues=%u jobs=%llu\n",
        loaded, recovered.bytes, recovered.partial, recovered.skipped, recovered.issues, started);
    Check(retained,
          "restart restores published lower bound without a background rescan");
    restored.Calculate(path.wstring());
    Check(Wait([&] { return Exact(restored, path, 108); }), "explicit retry can replace partial cached result with complete metadata scan");
    restored.Stop(); SetFileAttributesW(offline.c_str(), FILE_ATTRIBUTE_DIRECTORY);
}
uint64_t FileId(const fs::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 0;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(file, &info) != FALSE;
    CloseHandle(file);
    return ok ? (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow : 0;
}
// Each save replaces the cache with a new file, so a new file id is a rewrite.
unsigned Rewrites(const fs::path& file, DWORD ms) {
    unsigned count = 0;
    auto last = FileId(file);
    const auto end = GetTickCount64() + ms;
    while (GetTickCount64() < end) {
        Sleep(15);
        const auto id = FileId(file);
        if (id && id != last) { ++count; last = id; }
    }
    return count;
}
void CacheWrites(const fs::path& root) {
    const auto path = root / L"quiet" / L"watched";
    fs::create_directories(path); File(path / L"one.bin", 41);
    const auto cache = root / L"quiet" / L"folder_sizes.json";
    {
        FolderSizes sizes; sizes.SetIndexEnabled(false);
        sizes.SetCachePath([file = cache.wstring()] { return file; });
        sizes.Sync({{path.wstring()}}, {path.wstring()});
        Check(Wait([&] { return Exact(sizes, path, 41); }), "cache fixture reaches its first total");
        Check(Wait([&] { return FileId(cache) != 0; }, 8000), "the first total is saved");
        const DWORD attrs = GetFileAttributesW(cache.c_str());
        Check(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_HIDDEN),
              "the cache is written as a hidden file");
        const auto id = FileId(cache);
        const auto jobs = sizes.ReadStats().jobs_completed;
        sizes.Calculate(path.wstring());
        Check(Wait([&] { return sizes.ReadStats().jobs_completed > jobs && Exact(sizes, path, 41); }),
              "a recalculation finishes with the same total");
        Sleep(3600);
        Check(FileId(cache) == id, "a recalculation with the same total does not rewrite the cache");
        File(path / L"one.bin", 77);
        Check(Wait([&] { return Exact(sizes, path, 77); }), "a real change updates the total");
        Check(Wait([&] { return FileId(cache) != id; }, 8000), "a changed total is saved");
        sizes.Stop();
    }
    Check(!fs::exists(cache.wstring() + L".tmp"), "no temporary cache file is left behind");
    // The folder holding Pulse's data folder (%LOCALAPPDATA%) on screen: each
    // save changed the data folder, whose size was recalculated and saved
    // again, every 3 s for as long as the folder stayed open.
    const auto parent = root / L"loop", data = parent / L"Pulse";
    fs::create_directories(data); File(data / L"session.json", 300);
    const auto looped = data / L"folder_sizes.json";
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    sizes.SetCachePath([file = looped.wstring()] { return file; });
    sizes.Sync({{data.wstring()}}, {parent.wstring()});
    Check(Wait([&] { return FileId(looped) != 0; }, 8000), "the data folder total is saved");
    Sleep(10000);
    const auto rewrites = Rewrites(looped, 7000);
    std::printf("[CACHE] rewrites in 7 s with the parent folder shown: %u\n", rewrites);
    Check(rewrites == 0, "the cache is not rewritten over and over while its parent folder is shown");
    sizes.Stop();
    Check(folder_size::ReadValues(looped.wstring()).empty(),
          "cache ancestors are live-only and cannot feed back into persisted totals");
    const auto stable = FileId(looped);
    FolderSizeValue value{};
    value.has_value = true; value.bytes = 999999;
    Check(folder_size::WriteValues(looped.wstring(), {{data.wstring(), value}}) && FileId(looped) == stable,
          "changing a cache ancestor total does not recreate the temporary file");
}
void Attributes(const fs::path& path, DWORD attrs) {
    if (!SetFileAttributesW(path.c_str(), attrs)) throw std::runtime_error("attribute fixture failed");
}
void EmptinessProbe(const fs::path& root) {
    // Same rule as Tab::AllowsAttributes; unknown never claims emptiness.
    const uint8_t K = FolderContentKnown, V = FolderContentVisible, H = FolderContentHidden, S = FolderContentSystem;
    Check(!FolderLooksEmpty(0, false, false) && !FolderLooksEmpty(H, false, false), "unknown content never looks empty");
    Check(FolderLooksEmpty(K, false, false) && FolderLooksEmpty(K, true, true), "probed folder without entries looks empty");
    Check(!FolderLooksEmpty(K | V, false, false) && !FolderLooksEmpty(K | V | H | S, false, false),
          "a visible child is never empty");
    Check(FolderLooksEmpty(K | H, false, false) && !FolderLooksEmpty(K | H, true, false) && !FolderLooksEmpty(K | H, true, true),
          "hidden-only folder follows show hidden files");
    Check(FolderLooksEmpty(K | S, false, false) && FolderLooksEmpty(K | S, true, false) && !FolderLooksEmpty(K | S, true, true),
          "hidden system-only folder also needs protected OS files");
    Check(!FolderLooksEmpty(K | H | S, true, false), "hidden child shows even when system children stay hidden");

    FolderSizePaths locations;
    Check(!locations.CanAutoSize(L"\\\\server\\share", true) &&
          !locations.CanAutoSize(L"\\\\server\\share\\folder", false) &&
          locations.CanAutoSize(L"\\\\?\\UNC\\server\\share\\folder", true),
          "UNC auto size requires a visible child inside a share");
    const auto base = root / L"probe";
    const auto empty = base / L"empty", hidden = base / L"hidden_only", system = base / L"system_only";
    const auto visible = base / L"visible", nested = base / L"nested", crowded = base / L"crowded";
    for (const auto& dir : {empty, hidden, system, visible, nested / L"child", crowded}) fs::create_directories(dir);
    File(hidden / L"desktop.ini", 4); Attributes(hidden / L"desktop.ini", FILE_ATTRIBUTE_HIDDEN);
    File(system / L"thumbs.db", 4); Attributes(system / L"thumbs.db", FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    File(visible / L"note.txt", 4);
    for (int i = 0; i < 70; ++i) {
        const auto file = crowded / (L"h" + std::to_wstring(i));
        File(file, 1); Attributes(file, FILE_ATTRIBUTE_HIDDEN);
    }
    FolderSizes sizes; sizes.SetIndexEnabled(false);
    const std::vector<fs::path> dirs = {empty, hidden, system, visible, nested, crowded};
    const auto request = [&] {
        std::vector<std::wstring> paths;
        for (const auto& dir : dirs) paths.push_back(dir.wstring());
        paths.push_back(L"\\\\server\\share");
        sizes.Probe(std::move(paths));
    };
    const auto content = [&](const fs::path& dir) { return sizes.Content(dir.wstring()); };
    request();
    Check(Wait([&] {
        return std::all_of(dirs.begin(), dirs.end() - 1, [&](const auto& dir) { return content(dir) & K; });
    }), "visible folders are probed without a size request");
    Check(content(empty) == K, "empty folder probes as known with no children");
    Check(content(hidden) == (K | H), "hidden-only folder reports a hidden child");
    Check(content(system) == (K | S), "hidden system-only folder reports a system child");
    Check((content(visible) & V) && (content(nested) & V), "visible file or subfolder reports visible content");
    Sleep(200);
    Check(content(crowded) == 0, "folder past the hidden-entry cap stays unknown");
    Check(sizes.Content(L"\\\\server\\share") == 0, "share root is never probed");
    Check(sizes.ReadStats().jobs_started == 0, "emptiness probes start no size scans");

    // Watched: a change inside a probed folder updates it without waiting for expiry.
    sizes.Sync({}, {base.wstring()});
    Sleep(500);
    request();
    File(empty / L"new.txt", 1);
    Check(Wait([&] { return (content(empty) & V) != 0; }, 3000), "file created in empty folder clears empty state");
    fs::remove(empty / L"new.txt");
    Check(Wait([&] { return content(empty) == K; }, 3000), "deleting the last file restores empty state");
    sizes.Stop();
}
std::vector<FolderSizeRequest> Children(const std::wstring& path) {
    std::vector<FolderSizeRequest> rows;
    WIN32_FIND_DATAW data{};
    const auto pattern = path + (path.back() == L'\\' ? L"*" : L"\\*");
    const HANDLE find = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) throw std::runtime_error("cannot enumerate authorized test directory");
    do {
        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(data.cFileName,L".") || !wcscmp(data.cFileName,L"..")) continue;
        rows.push_back({path + (path.back() == L'\\' ? L"" : L"\\") + data.cFileName});
    } while (rows.size() < 64 && FindNextFileW(find, &data));
    FindClose(find); return rows;
}
// Read-only probe: the caller supplies independently measured logical sizes.
void RootRows(int argc, wchar_t** argv) {
    if (argc < 4 || argc % 2 != 0) throw std::runtime_error("expected root-child path/bytes pairs");
    std::vector<FolderSizeRequest> rows;
    std::vector<uint64_t> expected;
    for (int i = 2; i < argc; i += 2) {
        const fs::path path(argv[i]);
        if (!path.is_absolute() || path.parent_path() != path.root_path() || path == path.root_path())
            throw std::runtime_error("expected a direct child of a drive root");
        rows.push_back({path.wstring(), true, false});
        expected.push_back(std::stoull(argv[i + 1]));
    }
    const auto volume = fs::path(rows.front().path).root_path().wstring();
    FolderSizes sizes;
    sizes.SetIndexEnabled(false);
    sizes.Sync(rows, {volume});
    Sleep(500);
    Check(sizes.ReadStats().jobs_started == 0, "offscreen overview rows do not trigger whole-tree walks");
    for (auto& row : rows) row.visible = true;
    const auto start = std::chrono::steady_clock::now();
    sizes.Sync(rows, {volume});
    const auto sync_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count();
    const auto count = [&] {
        size_t n = 0;
        for (size_t i = 0; i < rows.size(); ++i) n += Exact(sizes, rows[i].path, expected[i]);
        return n;
    };
    const bool ready = Wait([&] { return count() == rows.size(); }, 5000);
    const auto elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count();
    const auto stats = sizes.ReadStats();
    std::printf("[ROOT] exact=%zu/%zu sync_ms=%.3f elapsed_ms=%.1f jobs=%llu entries=%llu watches=%llu\n",
        count(), rows.size(), sync_ms, elapsed_ms, stats.jobs_started, stats.entries_scanned, stats.active_watches);
    Check(ready, "visible root children reach independent exact byte totals without index, cache or click");
    Check(stats.active_watches == 0, "drive root has no recursive watch");
    sizes.Sync({}, {}); sizes.Sync(rows, {volume}); Sleep(400);
    Check(count() == rows.size() && sizes.ReadStats().entries_scanned == stats.entries_scanned,
          "hot return retains all totals without additional enumeration");
    sizes.Stop();
}
void RealMachine() {
    const std::wstring volume = L"C:\\";
    wchar_t buffer[32768]{};
    if (!GetEnvironmentVariableW(L"ProgramFiles(x86)", buffer, ARRAYSIZE(buffer))) throw std::runtime_error("ProgramFiles(x86) not configured");
    const std::wstring programs = buffer;
    const auto root_rows = Children(volume), program_rows = Children(programs);
    pulse::index::IndexFeedConnection diagnostic(nullptr);
    std::vector<pulse::index::IndexedFolderSize> diagnostic_values;
    const bool index_reply = diagnostic.FolderSizes({programs}, diagnostic_values);
    std::printf("[REAL-INDEX] protocol_reply=%d available=%d\n", index_reply,
        !diagnostic_values.empty() && diagnostic_values[0].available);
    FolderSizes sizes;
    const auto cache = (fs::current_path()/L"bench_data"/L"folder-experience-real-cache.json").wstring();
    sizes.SetCachePath([cache] { return cache; });
    // A drive row itself is never an automatic walk. Top-level directories
    // requested only for sorting can obtain estimates, but likewise do no walking.
    auto offscreen = root_rows;
    for (auto& row : offscreen) row.visible = false;
    offscreen.push_back({volume});
    sizes.Sync(offscreen, {volume}); Sleep(1000);
    const auto baseline = sizes.ReadStats();
    Check(baseline.jobs_started == 0 && baseline.active_watches == 0,
          "drive and offscreen overview rows start no full-tree scan or volume-recursive watch");
    // Entering a newly watched subtree reconciles pre-watch snapshots, including
    // a Partial -> Cached transition with identical bytes. Measure *hot* state
    // stability only after arming the same watch used by the navigation loop.
    sizes.Sync({}, {programs});
    Check(Wait([&] { return sizes.ReadStats().active_watches != 0; }), "hot navigation watch is armed before baseline");
    sizes.Sync(root_rows, {volume}); Sleep(4000);
    std::map<std::wstring,FolderSizeValue> published;
    for (const auto& row : root_rows) published[row.path] = sizes.Get(row.path);
    const auto start = GetTickCount64();
    unsigned changes = 0;
    for (unsigned i = 0; i < 20; ++i) {
        sizes.Sync(program_rows, {programs}); Sleep(20);
        sizes.Sync({}, {});
        sizes.Sync(root_rows, {volume});
        for (const auto& row : root_rows) {
            const auto value = sizes.Get(row.path), previous = published[row.path];
            if (previous.has_value && (previous.bytes != value.bytes || previous.state != value.state || !value.has_value)) ++changes;
        }
        Sleep(20);
    }
    Sleep(300);
    // Visible overview folders can finish in the background during navigation.
    std::printf("[REAL] program navigation jobs_started=%llu\n", sizes.ReadStats().jobs_started);
    Check(changes == 0, "known real overview labels stay stable through 20 navigation cycles");
    std::printf("[REAL] cycles_ms=%llu known_changes=%u index_queries=%llu watches=%llu\n",
                GetTickCount64()-start, changes, sizes.ReadStats().index_queries, sizes.ReadStats().active_watches);
    size_t known = 0;
    for (const auto& row : root_rows) {
        const auto value = sizes.Get(row.path); known += value.has_value;
        std::wprintf(L"[REAL-VALUE] %ls bytes=%llu known=%d state=%d source=%d partial=%d\n", row.path.c_str(),
                     value.bytes, value.has_value, int(value.state), int(value.source), value.partial);
    }
    std::printf("[REAL] known_root_rows=%zu total_root_rows=%zu\n",known,root_rows.size());
    const auto old = sizes.Get(programs);
    sizes.Calculate(programs);
    bool kept = true;
    const auto until = GetTickCount64() + 60000;
    while (sizes.GetWork(programs).Running() && GetTickCount64() < until) {
        const auto value = sizes.Get(programs);
        const auto work = sizes.GetWork(programs);
        if (work.Running() && old.has_value && (!value.has_value || value.bytes != old.bytes)) kept = false;
        Sleep(20);
    }
    const auto work = sizes.GetWork(programs);
    Check(kept, "real manual calculation does not replace displayed value with moving subtotals");
    if (work.Running()) {
        sizes.Cancel(programs);
        std::printf("[REAL] explicit scan cancelled at 60-second test limit; entries=%llu subtotal=%llu (not a final total)\n",work.entries,work.bytes);
    } else {
        const auto result = sizes.Get(programs);
        std::printf("[REAL] explicit scan finished bytes=%llu partial=%d skipped=%llu issues=%u\n",
                    result.bytes,result.partial,result.skipped,result.issues);
        Check(result.has_value && (result.partial || result.state == FolderSizeState::Ready), "real calculation reports completeness honestly");
    }
    const auto final = sizes.Get(programs);
    if (final.has_value) {
        const auto started = sizes.ReadStats().jobs_started;
        for (unsigned i=0; i<20; ++i) {
            sizes.Sync(program_rows,{programs}); sizes.Sync({},{}); sizes.Sync(root_rows,{volume});
            Check(sizes.Get(programs).has_value && sizes.Get(programs).bytes == final.bytes,
                  "real measured Program Files bytes survive navigation without subtotals");
        }
        Sleep(300);
        const auto returned = sizes.Get(programs);
        Check(returned.verified_at == final.verified_at && returned.bytes == final.bytes &&
              !sizes.GetWork(programs).Running(), "mixed overview keeps the same completed Program Files measurement");
        std::printf("[REAL-HOT] all_rows_jobs=%llu program_stamp_unchanged=%d\n",
                    sizes.ReadStats().jobs_started-started, returned.verified_at == final.verified_at);
        // jobs_started is global. Isolate this already measured row for the
        // zero-I/O assertion; unrelated cold visible rows should start walks.
        sizes.Sync({{programs}}, {volume}); Sleep(300);
        const auto hot = sizes.ReadStats();
        for (unsigned i = 0; i < 20; ++i) {
            sizes.Sync({}, {}); sizes.Sync({{programs}}, {volume});
            Check(sizes.Get(programs).bytes == final.bytes && sizes.Get(programs).has_value,
                  "isolated hot return immediately retains the measured row");
        }
        Sleep(300);
        Check(sizes.ReadStats().jobs_started == hot.jobs_started &&
              sizes.ReadStats().entries_scanned == hot.entries_scanned,
              "real measured Program Files is not rescanned on return");
    } else std::printf("[LIMIT] no completed real total available for the measured-value navigation check\n");
    sizes.Stop();
}
}
int wmain(int argc,wchar_t** argv) {
    try {
        if (argc==2 && std::wstring(argv[1])==L"--real-readonly") RealMachine();
        else if (argc >= 2 && std::wstring(argv[1]) == L"--root-rows") RootRows(argc, argv);
        else if (argc == 3 && std::wstring(argv[1]) == L"--budget-only") {
            // Any existing tree: its exact total comes from an explicit calculation first.
            FolderSizes reference; reference.SetIndexEnabled(false);
            reference.Sync({{argv[2], false}}, {});
            reference.Calculate(argv[2]);
            if (!Wait([&] { return reference.Get(argv[2]).state == FolderSizeState::Ready; }, 120000))
                throw std::runtime_error("budget comparison requires a complete reference walk");
            const auto total = reference.Get(argv[2]).bytes; reference.Stop();
            const auto scratch = fs::current_path() / L"bench_data" /
                (L"folder_budget_" + std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64()));
            AutomaticBudget(argv[2], total, scratch);
        }
        else {
            const auto root=fs::current_path()/L"bench_data"/(L"folder_experience_"+std::to_wstring(GetCurrentProcessId())+L"_"+std::to_wstring(GetTickCount64()));
            const bool mapped = argc == 2 && std::wstring_view(argv[1]) == L"--mapped-only";
            const bool mapped_scroll = argc == 2 && std::wstring_view(argv[1]) == L"--mapped-scroll";
            if ((mapped || mapped_scroll) && (GetDriveTypeW(root.root_path().c_str()) != DRIVE_REMOTE ||
                pulse::index::network_share::ResolveSharePath(root.root_path().wstring()).empty()))
                throw std::runtime_error("run from a disposable Windows SMB mapped drive");
            fs::create_directories(root);
            if (mapped) MappedRows(root);
            else if (mapped_scroll || (argc == 2 && std::wstring_view(argv[1]) == L"--unc-scroll"))
                NetworkScroll(root, mapped_scroll);
            else if (argc == 2 && std::wstring(argv[1]) == L"--unc-only") {
                // Opt in on a host exposing its own drive via an administrative share.
                const auto local = root.wstring();
                const fs::path unc = L"\\\\localhost\\" + local.substr(0, 1) + L"$" + local.substr(2);
                const auto empty = (unc / L"empty").wstring(), full = (unc / L"full").wstring();
                fs::create_directories(root / L"empty");
                fs::create_directories(root / L"full");
                File(root / L"full" / L"item", 123);
                FolderSizes sizes; sizes.SetIndexEnabled(false);
                sizes.Sync({{empty, false}, {full, true, false}}, {});
                sizes.Probe({empty, full});
                Check(Wait([&] { return FolderLooksEmpty(sizes.Content(empty), true, true) &&
                    (sizes.Content(full) & FolderContentVisible); }), "UNC empty and nonempty probes");
                Check(!sizes.ReadStats().jobs_started, "manual and sort-only UNC rows do not scan");
                sizes.Sync({{empty}, {full}}, {});
                Check(Wait([&] { return sizes.Get(empty).state == FolderSizeState::Ready &&
                    sizes.Get(empty).bytes == 0 && sizes.Get(full).bytes == 123; }), "UNC visible sizes without click");
                sizes.Stop();
            } else if (argc == 2 && std::wstring(argv[1]) == L"--resume-only") {
                BudgetContinuation(root);
            } else if (argc == 2 && std::wstring(argv[1]) == L"--sync-hot-only") {
                SyncHot(root);
            } else if (argc == 2 && std::wstring(argv[1]) == L"--probe-only") {
                EmptinessProbe(root);
            } else if (argc == 2 && std::wstring(argv[1]) == L"--cache-only") {
                CacheWrites(root);
            } else if (argc == 2 && std::wstring(argv[1]) == L"--persistence-only") {
                for (unsigned i = 0; i < 30; ++i) FailureAndPersistence(root / std::to_wstring(i));
            } else {
                Navigation(root); StableManualAndBudget(root); FailureAndPersistence(root); EmptinessProbe(root);
                CacheWrites(root);
            }
            std::wprintf(L"[FIXTURE] %ls\n",root.c_str());
        }
    } catch(const std::exception& e) {Check(false,e.what());}
    std::printf("[SUMMARY] checks=%u failures=%u\n",checks,failures);
    return failures ? 1 : 0;
}
