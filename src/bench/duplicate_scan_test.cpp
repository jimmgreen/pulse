#include "../app/duplicate_scan.h"
#include "../app/dup_recycle_preflight.h"
#include "../app/ai_dup_scan.h"
#include <chrono>
#include <fstream>
#include <tuple>
#include <stdexcept>
#include "../ops/ops_manager.h"
#include <algorithm>
#include <filesystem>

#include <cstdio>

using namespace pulse;

namespace {

int passed = 0;
int failed = 0;

void Check(bool condition, const wchar_t* name) {
    ++(condition ? passed : failed);
    wprintf(L"[%s] %s\n", condition ? L"PASS" : L"FAIL", name);
}

void TestDeletedKeepers() {
    app::DuplicateScanSession session;
    session.generation = 44;
    index::ContentSearchProgress progress;
    progress.generation = 44;
    progress.done = true;
    index::ContentHit keeper, extra, third;
    keeper.path = L"C:\\scan\\kept\\a.bin";
    keeper.group = 1; keeper.modified = 30; keeper.size = 100;
    extra = keeper; extra.path = L"C:\\scan\\other\\b.bin"; extra.modified = 20;
    third = extra; third.path = L"C:\\scan\\other\\c.bin"; third.modified = 10;
    session.ApplyUpdate(progress, {keeper, extra, third});
    ops::OpRequest request;
    Check(session.BuildCleanupRequest(request, 0) && request.duplicate_cleanup &&
              request.sources.size() == 2 && request.duplicate_groups.size() == 1 &&
              request.duplicate_groups[0].keeper.path == keeper.path,
          L"group cleanup carries keeper and candidate snapshots");
    Check(session.BuildCleanupRequest(request) && request.sources.size() == 2,
          L"all cleanup uses the same guarded request");
    session.RemoveDeleted({L"c:\\SCAN\\kep"});
    Check(session.groups.size() == 1, L"deletion respects path component boundaries");
    session.RemoveDeleted({L"c:\\SCAN\\KEPT\\"});
    Check(session.groups.empty() && !session.BuildCleanupRequest(request, 0) &&
              !session.BuildCleanupRequest(request),
          L"deleted keeper parent invalidates group and all cleanup");
    session.ApplyUpdate(progress, {extra, third});
    Check(session.groups.empty(), L"late results cannot revive an invalidated keeper group");
    session.ResetResults();
    session.ApplyUpdate(progress, {keeper, extra, third});
    Check(session.groups.size() == 1, L"new scan resets invalidated group identities");
    session.RemoveDeleted({keeper.path});
    Check(!session.BuildCleanupRequest(request), L"direct keeper deletion requires a new scan");
    session.ResetResults();
    session.ApplyUpdate(progress, {keeper, extra, third});
    session.RemoveDeleted({extra.path});
    Check(session.BuildCleanupRequest(request) && request.sources == std::vector<std::wstring>{third.path},
          L"deleting an extra preserves the keeper and remaining candidate");
    session.scanning = true;
    Check(!session.BuildCleanupRequest(request, 0) && !session.BuildCleanupRequest(request),
          L"cleanup is rejected while scanning");
    session.ResetResults();
    keeper.path = L"\\\\?\\UNC\\server\\share\\kept\\a.bin";
    session.ApplyUpdate(progress, {keeper, extra});
    session.RemoveDeleted({L"\\\\server\\share\\kept"});
    Check(session.groups.empty(), L"UNC extended scan paths match ordinary deleted parent paths");
    session.ResetResults();
    keeper.path = L"\\\\?\\C:\\scan\\kept\\a.bin";
    session.ApplyUpdate(progress, {keeper, extra});
    session.RemoveDeleted({L"C:/scan/kept/"});
    Check(session.groups.empty(), L"long path prefixes and separator styles do not preserve stale keepers");
}

void TestCleanupGuard() {
    namespace fs = std::filesystem;
    const fs::path root = fs::absolute(fs::path(__FILE__).parent_path().parent_path().parent_path() /
        L"bench_data" / (L"duplicate-guard-" + std::to_wstring(GetCurrentProcessId()) +
                         L"-" + std::to_wstring(GetTickCount64())));
    std::error_code error;
    fs::create_directories(root.parent_path(), error);
    const bool created = fs::create_directory(root, error);
    Check(created, L"guard fixture is an isolated new directory");
    if (!created) return;
    const auto kept = (root / L"keeper.bin").wstring();
    const auto extra = (root / L"extra.bin").wstring();
    const std::string bytes(131073, 'x');
    auto write = [&](const std::wstring& file, const std::string& data, const FILETIME* modified = nullptr) {
        HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        bool ok = WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
                  written == data.size();
        if (modified) ok = SetFileTime(handle, nullptr, nullptr, modified) && ok;
        CloseHandle(handle);
        return ok;
    };
    auto snapshot = [&](const std::wstring& file) {
        WIN32_FILE_ATTRIBUTE_DATA data{};
        Check(GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &data) != FALSE,
              L"guard fixture metadata is readable");
        return ops::DuplicateCleanupFile{file,
            (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow,
            (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime};
    };
    Check(write(kept, bytes) && write(extra, bytes), L"guard fixture files created");
    ops::DuplicateCleanupGroup group{snapshot(kept), {snapshot(extra)}};
    const std::vector<std::wstring> sources{extra};
    const auto running = [] { return false; };
    {
        ops::DuplicateCleanupGuard guard;
        Check(guard.Validate({group}, sources, running), L"identical unchanged files pass cleanup verification");
        HANDLE writer = CreateFileW(kept.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
        Check(writer == INVALID_HANDLE_VALUE, L"keeper remains protected against concurrent writes");
        if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
        Check(!DeleteFileW(kept.c_str()) && GetLastError() == ERROR_SHARING_VIOLATION,
              L"keeper remains protected against deletion through cleanup lifetime");
    }
    {
        ops::DuplicateCleanupGuard guard;
        Check(!guard.Validate({group}, {kept}, running), L"unverified source substitution is rejected");
    }
    {
        ops::DuplicateCleanupGuard guard;
        int polls = 0;
        Check(!guard.Validate({group}, sources, [&] { return ++polls >= 4; }),
              L"verification stops on cancellation during content reads");
    }
    const FILETIME timestamp{static_cast<DWORD>(group.extras[0].modified),
                             static_cast<DWORD>(group.extras[0].modified >> 32)};
    std::string changed = bytes; changed.back() = 'y';
    Check(write(extra, changed, &timestamp), L"candidate fixture changed with original size and timestamp");
    {
        ops::DuplicateCleanupGuard guard;
        Check(!guard.Validate({group}, sources, running), L"changed candidate content is rejected despite matching metadata");
    }
    {
        const auto kept_two = (root / L"keeper-two.bin").wstring();
        const auto extra_two = (root / L"extra-two.bin").wstring();
        Check(write(kept_two, bytes) && write(extra_two, bytes), L"independent group fixture created");
        ops::DuplicateCleanupGroup valid{snapshot(kept_two), {snapshot(extra_two)}};
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection({group, valid}, {extra, extra_two}, running);
            Check(selected.plan_valid && !selected.cancelled && selected.rejected_groups == 1 &&
                  selected.accepted == std::vector<std::wstring>{extra_two},
                  L"stale content rejects its whole group without blocking an independent verified group");
        }
        {
            ops::DuplicateCleanupGuard guard;
            const auto invalid = guard.ValidateSelection({group, valid}, {extra_two, extra}, running);
            Check(!invalid.plan_valid && invalid.accepted.empty() && !invalid.bytes_read,
                  L"wrong source ordering rejects the whole plan before reading or accepting anything");
        }
        Check(DeleteFileW(extra_two.c_str()) && DeleteFileW(kept_two.c_str()), L"extra guard fixtures cleaned up");
    }
    Check(write(extra, bytes, &timestamp), L"candidate fixture restored");
    {
        auto stale = group; ++stale.keeper.modified;
        ops::DuplicateCleanupGuard guard;
        Check(!guard.Validate({stale}, sources, running), L"stale keeper metadata requires a new scan");
    }
    const auto moved = (root / L"moved.bin").wstring();
    Check(MoveFileW(kept.c_str(), moved.c_str()) != FALSE, L"keeper fixture moved after scan");
    {
        ops::DuplicateCleanupGuard guard;
        Check(!guard.Validate({group}, sources, running), L"missing keeper blocks deletion of surviving candidate");
    }
    Check(DeleteFileW(extra.c_str()) && DeleteFileW(moved.c_str()),
          L"guard fixture handles released and isolated files cleaned up");

    // 1. Unsampled-region, cross-4 MiB boundary, bidirectional tampering, and cross-chunk cancellation.
    {
        const size_t large_size = 4 * 1024 * 1024 + 128 * 1024;
        const size_t chunk1_unsampled = 100 * 1024;
        const size_t chunk2_unsampled = 4 * 1024 * 1024 + 4 * 1024;
        const auto u_kept = (root / L"unsampled_keeper.bin").wstring();
        const auto u_extra = (root / L"unsampled_extra.bin").wstring();
        const std::string large_bytes(large_size, 'a');
        Check(write(u_kept, large_bytes) && write(u_extra, large_bytes),
              L"unsampled-region guard fixture files created");
        ops::DuplicateCleanupGroup u_group{snapshot(u_kept), {snapshot(u_extra)}};
        const FILETIME k_ts{static_cast<DWORD>(u_group.keeper.modified),
                            static_cast<DWORD>(u_group.keeper.modified >> 32)};
        const FILETIME e_ts{static_cast<DWORD>(u_group.extras[0].modified),
                            static_cast<DWORD>(u_group.extras[0].modified >> 32)};

        // 1a. Chunk 1 unsampled region on extra (outside head/middle/tail 64 KiB windows).
        std::string u_tampered = large_bytes;
        u_tampered[chunk1_unsampled] = 'z';
        Check(write(u_extra, u_tampered, &e_ts),
              L"chunk 1 unsampled region on extra tampered with original size and timestamp");
        {
            ops::DuplicateCleanupGuard guard;
            Check(!guard.Validate({u_group}, {u_extra}, running),
                  L"chunk 1 unsampled-region tampering on extra is rejected by Validate");
        }
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection({u_group}, {u_extra}, running);
            Check(selected.plan_valid && !selected.cancelled &&
                  selected.rejected_groups == 1 && selected.accepted.empty() &&
                  selected.bytes_read == 8ull * 1024 * 1024,
                  L"chunk 1 unsampled-region tampering preserves the group via ValidateSelection");
        }

        // 1b. Chunk 2 past 4 MiB boundary (outside tail 64 KiB) on extra.
        u_tampered = large_bytes;
        u_tampered[chunk2_unsampled] = 'y';
        Check(write(u_extra, u_tampered, &e_ts),
              L"chunk 2 unsampled region on extra tampered with original size and timestamp");
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection({u_group}, {u_extra}, running);
            Check(selected.plan_valid && !selected.cancelled &&
                  selected.rejected_groups == 1 && selected.accepted.empty() &&
                  selected.bytes_read == 2ull * large_size,
                  L"chunk 2 tampering past 4 MiB boundary on extra is rejected");
        }

        // 1c. Chunk 2 unsampled region on keeper (restore extra first).
        Check(write(u_extra, large_bytes, &e_ts), L"extra restored before keeper tampering test");
        u_tampered = large_bytes;
        u_tampered[chunk2_unsampled] = 'k';
        Check(write(u_kept, u_tampered, &k_ts),
              L"chunk 2 unsampled region on keeper tampered with original size and timestamp");
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection({u_group}, {u_extra}, running);
            Check(selected.plan_valid && !selected.cancelled &&
                  selected.rejected_groups == 1 && selected.accepted.empty() &&
                  selected.bytes_read == 2ull * large_size,
                  L"chunk 2 tampering past 4 MiB boundary on keeper is rejected");
        }

        // 1d. Cross-chunk cancellation between chunk 1 (4 MiB) and chunk 2.
        Check(write(u_kept, large_bytes, &k_ts), L"keeper restored before cross-chunk cancel test");
        {
            ops::DuplicateCleanupGuard guard;
            int polls = 0;
            const auto selected = guard.ValidateSelection(
                {u_group}, {u_extra}, [&] { return ++polls >= 6; });
            Check(selected.plan_valid && selected.cancelled &&
                  selected.accepted.empty() && selected.bytes_read == 8ull * 1024 * 1024,
                  L"cross-chunk cancellation stops cleanly after chunk 1 (8 MiB read)");
        }

        Check(DeleteFileW(u_extra.c_str()) && DeleteFileW(u_kept.c_str()),
              L"unsampled-region guard fixtures cleaned up");
    }

    // 2. Cross-4 MiB single-pass keeper read for multi-extra groups: bytes_read == (1 + M) * size.
    {
        const size_t file_size = 4 * 1024 * 1024 + 64 * 1024;
        const size_t chunk2_offset = 4 * 1024 * 1024 + 4 * 1024;
        const std::string multi_bytes(file_size, 'm');
        const auto m_kept = (root / L"multi_keeper.bin").wstring();
        const auto m_e1 = (root / L"multi_extra1.bin").wstring();
        const auto m_e2 = (root / L"multi_extra2.bin").wstring();
        const auto m_e3 = (root / L"multi_extra3.bin").wstring();
        Check(write(m_kept, multi_bytes) && write(m_e1, multi_bytes) &&
              write(m_e2, multi_bytes) && write(m_e3, multi_bytes),
              L"multi-extra guard fixture files created");
        ops::DuplicateCleanupGroup m_group{
            snapshot(m_kept), {snapshot(m_e1), snapshot(m_e2), snapshot(m_e3)}};
        const std::vector<std::wstring> m_sources{m_e1, m_e2, m_e3};
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection({m_group}, m_sources, running);
            Check(selected.plan_valid && !selected.cancelled && selected.rejected_groups == 0 &&
                  selected.accepted == m_sources &&
                  selected.bytes_read == 4ull * file_size,
                  L"cross-4 MiB multi-extra group reads keeper only once during full verification");
        }

        // 3. Chunk-2 partial tampering in a multi-extra group rejects the whole group without blocking others.
        const auto v_kept = (root / L"valid_keeper.bin").wstring();
        const auto v_extra = (root / L"valid_extra.bin").wstring();
        Check(write(v_kept, multi_bytes) && write(v_extra, multi_bytes),
              L"independent valid group fixture created");
        ops::DuplicateCleanupGroup bad_multi{
            snapshot(m_kept), {snapshot(m_e1), snapshot(m_e2)}};
        ops::DuplicateCleanupGroup good_group{snapshot(v_kept), {snapshot(v_extra)}};
        const FILETIME e2_ts{static_cast<DWORD>(bad_multi.extras[1].modified),
                             static_cast<DWORD>(bad_multi.extras[1].modified >> 32)};
        std::string m_tampered = multi_bytes;
        m_tampered[chunk2_offset] = 'q';
        Check(write(m_e2, m_tampered, &e2_ts),
              L"second extra chunk 2 tampered with original size and timestamp");
        {
            ops::DuplicateCleanupGuard guard;
            const auto selected = guard.ValidateSelection(
                {bad_multi, good_group}, {m_e1, m_e2, v_extra}, running);
            Check(selected.plan_valid && !selected.cancelled && selected.rejected_groups == 1 &&
                  selected.accepted == std::vector<std::wstring>{v_extra},
                  L"tampered second extra in chunk 2 rejects its whole group without blocking an independent group");
            Check(DeleteFileW(m_e1.c_str()) && DeleteFileW(m_e2.c_str()),
                  L"rejected multi-extra group handles are released immediately");
        }
        Check(DeleteFileW(m_e3.c_str()) && DeleteFileW(m_kept.c_str()) &&
              DeleteFileW(v_extra.c_str()) && DeleteFileW(v_kept.c_str()),
              L"multi-extra guard fixtures cleaned up");
    }

    // 4. Hardlink policy: reject extra hardlinked to keeper, allow extras hardlinked to each other.
    {
        const auto hl_kept = (root / L"hl_keeper.bin").wstring();
        const auto hl_extra_same = (root / L"hl_extra_same.bin").wstring();
        const auto hl_extra_a = (root / L"hl_extra_a.bin").wstring();
        const auto hl_extra_b = (root / L"hl_extra_b.bin").wstring();
        const std::string hl_bytes(8192, 'h');
        Check(write(hl_kept, hl_bytes) && write(hl_extra_a, hl_bytes),
              L"hardlink guard fixture files created");
        const bool hl_same_ok = CreateHardLinkW(hl_extra_same.c_str(), hl_kept.c_str(), nullptr) != FALSE;
        const bool hl_pair_ok = CreateHardLinkW(hl_extra_b.c_str(), hl_extra_a.c_str(), nullptr) != FALSE;
        if (hl_same_ok) {
            ops::DuplicateCleanupGroup same_as_keeper{snapshot(hl_kept), {snapshot(hl_extra_same)}};
            {
                ops::DuplicateCleanupGuard guard;
                const auto selected = guard.ValidateSelection({same_as_keeper}, {hl_extra_same}, running);
                Check(selected.plan_valid && !selected.cancelled &&
                      selected.rejected_groups == 1 && selected.accepted.empty(),
                      L"extra hardlinked to keeper is rejected to protect keeper identity");
            }
            Check(DeleteFileW(hl_extra_same.c_str()) != FALSE, L"hardlink alias to keeper cleaned up");
        }
        if (hl_pair_ok) {
            ops::DuplicateCleanupGroup linked_extras{
                snapshot(hl_kept), {snapshot(hl_extra_a), snapshot(hl_extra_b)}};
            {
                ops::DuplicateCleanupGuard guard;
                const auto selected = guard.ValidateSelection(
                    {linked_extras}, {hl_extra_a, hl_extra_b}, running);
                Check(selected.plan_valid && !selected.cancelled &&
                      selected.rejected_groups == 0 && selected.accepted.size() == 2,
                      L"extras hardlinked to each other are accepted when distinct from keeper");
            }
            Check(DeleteFileW(hl_extra_b.c_str()) != FALSE, L"hardlink alias between extras cleaned up");
        }
        Check(DeleteFileW(hl_extra_a.c_str()) && DeleteFileW(hl_kept.c_str()),
              L"hardlink base fixtures cleaned up");
    }

    Check(RemoveDirectoryW(root.c_str()) != FALSE, L"guard fixture root directory removed");
}

void TestRecyclePreflight() {
    using namespace app::dup;
    std::atomic<bool> stop{false};
    std::map<wchar_t, RecycleDemand> demand;
    AddRecycleDemand(demand[L'C'], 850);
    AddRecycleDemand(demand[L'D'], 50);
    const auto known = [](wchar_t drive, uint64_t, const std::atomic<bool>&) {
        return drive == L'C' ? RecycleCapacity{true, true, 1000, 300}
                             : RecycleCapacity{true, true, 100, 20};
    };
    auto result = PlanRecycle(demand, known, stop);
    Check(result.kind == RecycleDecisionKind::Tight && result.drive == L'C' && result.free == 700,
          L"candidate size and the tight warning are derived per drive");
    AddRecycleDemand(demand[L'D'], 101);
    result = PlanRecycle(demand, known, stop);
    Check(result.kind == RecycleDecisionKind::Permanent && result.drive == L'D',
          L"oversized file is classified as permanent on its own volume");
    Check(!NeedsPermanentDelete(known(L'C', 850, stop), 850) &&
          !NeedsPermanentDelete(known(L'D', 101, stop), 50) &&
          NeedsPermanentDelete(known(L'D', 101, stop), 101) &&
          !NeedsPermanentDelete({}, 101) && NeedsPermanentDelete({true, false}, 1),
          L"split mixed drives and oversized files without promoting smaller or unknown files");
    const auto unknown = [](wchar_t drive, uint64_t, const std::atomic<bool>&) {
        return drive == L'C' ? RecycleCapacity{true, false} : RecycleCapacity{};
    };
    Check(PlanRecycle(demand, unknown, stop).kind == RecycleDecisionKind::Unknown,
          L"uncertain mixed-volume policy never authorizes permanent deletion");
    const auto empty_capacity = [](wchar_t, uint64_t, const std::atomic<bool>&) {
        return RecycleCapacity{true, true, 100, 100};
    };
    const auto zero = PlanRecycle({{L'X', {1, 1}}}, empty_capacity, stop);
    Check(zero.kind == RecycleDecisionKind::Tight && zero.free == 0,
          L"zero space is a valid tight warning, not an unknown sentinel");
    RecycleDemand saturated{UINT64_MAX - 5, 2};
    AddRecycleDemand(saturated, 10);
    Check(saturated.total == UINT64_MAX && saturated.largest == 10, L"large demand saturates without wrapping");

    constexpr UINT heartbeat = WM_APP + 15, ready = WM_APP + 16;
    const HWND window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                         GetModuleHandleW(nullptr), nullptr);
    Check(window != nullptr, L"create isolated Windows message target");
    if (!window) return;
    const DWORD ui_tid = GetCurrentThreadId();
    const auto synchronous_start = GetTickCount64();
    PostMessageW(window, heartbeat, 0, 0);
    const auto inline_result = PlanRecycle({{L'D', {25, 25}}},
        [](wchar_t, uint64_t, const std::atomic<bool>&) {
            Sleep(250);
            return RecycleCapacity{true, true, 512, 16};
        }, stop);
    MSG baseline_message{};
    const bool baseline_dispatched = PeekMessageW(&baseline_message, window, heartbeat, heartbeat, PM_REMOVE);
    if (baseline_dispatched) DispatchMessageW(&baseline_message);
    const auto inline_lag = GetTickCount64() - synchronous_start;
    Check(baseline_dispatched && inline_lag >= 240 && inline_result.kind == RecycleDecisionKind::Room,
          L"an inline slow probe delays an already-posted Windows message");
    wprintf(L"[PROBE] synchronous_heartbeat_ms=%llu\n", static_cast<unsigned long long>(inline_lag));
    for (const bool cancel_after_heartbeat : {false, true}) {
        const auto job = std::make_shared<RecycleProbeJob>();
        const auto began = GetTickCount64();
        const auto ran_on = std::make_shared<std::atomic<DWORD>>(0);
        const bool started = StartRecycleProbe(job, std::map<wchar_t, RecycleDemand>{{L'D', {25, 25}}},
            [ran_on](wchar_t, uint64_t, const std::atomic<bool>& cancelled) {
                *ran_on = GetCurrentThreadId();
                const auto start = GetTickCount64();
                while (!cancelled.load() && GetTickCount64() - start < 250) Sleep(1);
                return RecycleCapacity{true, true, 512, 16};
            }, [window, ready] { PostMessageW(window, ready, 0, 0); });
        PostMessageW(window, heartbeat, 0, 0);
        bool dispatched_during_probe = false, notified = false;
        uint64_t heartbeat_ms = 0;
        MSG msg{};
        while (started && !notified && GetTickCount64() - began < 2000) {
            if (!PeekMessageW(&msg, window, 0, 0, PM_REMOVE)) { Sleep(1); continue; }
            if (msg.message == heartbeat) {
                heartbeat_ms = GetTickCount64() - began;
                dispatched_during_probe = !job->ready.load(std::memory_order_acquire);
                if (cancel_after_heartbeat) job->cancel = true;
            } else if (msg.message == ready) {
                notified = job->ready.load(std::memory_order_acquire);
            }
            DispatchMessageW(&msg);
        }
        Check(started && dispatched_during_probe && notified &&
             (!cancel_after_heartbeat ? ran_on->load() != 0 && ran_on->load() != ui_tid : true),
             cancel_after_heartbeat ? L"cancel can be processed in the Windows pump during the probe"
                                    : L"the Windows pump processes input while slow capacity I/O runs elsewhere");
        Check(notified && job->decision.kind == (cancel_after_heartbeat ? RecycleDecisionKind::Unknown : RecycleDecisionKind::Room),
              L"posted result is complete; cancelled work does not return a confirmation");
        wprintf(L"[PROBE] cancel=%d heartbeat_ms=%llu ready_ms=%llu\n", cancel_after_heartbeat,
                 static_cast<unsigned long long>(heartbeat_ms),
                 static_cast<unsigned long long>(GetTickCount64() - began));
    }
    DestroyWindow(window);
}

bool BenchCompare() {
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;
    using namespace pulse::app::ai;
    const auto base = fs::absolute(L"bench_data").lexically_normal();
    const auto root = base / (L"duplicate-check-ab-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directories(root)) return false;
    const auto snapshot = [](const fs::path& p) {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) throw std::runtime_error("stat");
        return ops::DuplicateCleanupFile{p.wstring(),
            (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow,
            (static_cast<uint64_t>(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime};
    };
    for (const auto& [label, count, bytes] : {std::tuple<const char*, int, size_t>{"large", 24, 8 * 1024 * 1024},
                                               {"tiny", 1024, 4096}}) {
        std::vector<ops::DuplicateCleanupGroup> groups;
        std::vector<std::wstring> candidates;
        const auto data_root = root / label;
        fs::create_directory(data_root);
        std::vector<char> data(bytes);
        for (int i = 0; i < count; ++i) {
            uint32_t seed = 0xA9230u + static_cast<uint32_t>(i);
            for (auto& b : data) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; b = static_cast<char>(seed); }
            const auto keep = data_root / (L"a" + std::to_wstring(i));
            const auto extra = data_root / (L"b" + std::to_wstring(i));
            for (const auto& p : {keep, extra}) {
                std::ofstream stream(p, std::ios::binary);
                if (!stream.write(data.data(), static_cast<std::streamsize>(data.size()))) return false;
            }
            groups.push_back({snapshot(keep), {snapshot(extra)}});
            candidates.push_back(extra.wstring());
        }
        const std::atomic<bool> stop{false};
        for (int round = 0; round < 6; ++round) {
            for (const bool old : {round % 2 == 0, round % 2 != 0}) {
                const auto start = Clock::now();
                if (old) {
                    for (const auto& g : groups) {
                        const auto& a = g.keeper;
                        const auto& b = g.extras.front();
                        if (!DupStillSame({a.path, a.size, a.modified}, {b.path, b.size, b.modified}, stop)) return false;
                    }
                }
                const auto middle = Clock::now();
                ops::DuplicateCleanupGuard guard;
                const auto result = guard.ValidateSelection(groups, candidates, [] { return false; });
                const auto end = Clock::now();
                if (!result.plan_valid || result.rejected_groups || result.accepted != candidates ||
                    result.bytes_read != 2ull * bytes * count) return false;
                auto ms = [](auto dt) { return std::chrono::duration<double, std::milli>(dt).count(); };
                wprintf(L"%hs %ls %d pairs=%d pre_ms=%.3f guard_ms=%.3f total_ms=%.3f bytes=%llu\n",
                    label, old ? L"twice" : L"once", round + 1, count, ms(middle - start),
                    ms(end - middle), ms(end - start),
                    static_cast<unsigned long long>(result.bytes_read * (old ? 2 : 1)));
            }
        }
    }
    // Only the generated, isolated tree, and never traverse a reparse point.
    if (root.parent_path() == base && root.filename().wstring().starts_with(L"duplicate-check-ab-") &&
        std::none_of(fs::recursive_directory_iterator(root), fs::recursive_directory_iterator{}, [](const auto& p) {
            return GetFileAttributesW(p.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT;
        })) fs::remove_all(root);
    return true;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && wcscmp(argv[1], L"--compare-verification") == 0) return BenchCompare() ? 0 : 1;
    TestRecyclePreflight();
    TestDeletedKeepers();
    TestCleanupGuard();
    app::DuplicateScanSession session;
    Check(app::DuplicateScanSession::DefaultMinimumBytes(app::DuplicateScanScope::Folder) == 1024,
          L"folder default minimum is 1 KB");
    Check(app::DuplicateScanSession::DefaultMinimumBytes(app::DuplicateScanScope::Drive) ==
              1024ull * 1024ull,
          L"drive default minimum is 1 MB");
    Check(app::DuplicateScanSession::NormalizeDriveRoot(L"c:") == L"C:\\" &&
              app::DuplicateScanSession::NormalizeDriveRoot(L"D:\\") == L"D:\\",
          L"drive roots normalize to X:\\");

    index::VolumeInfo fixed;
    fixed.mount_point = L"C:\\";
    fixed.kind = index::VolumeKind::Fixed;
    index::VolumeInfo usb;
    usb.mount_point = L"E:\\";
    usb.kind = index::VolumeKind::Removable;
    auto all = app::DuplicateScanSession::ResolveRoots(
        app::DuplicateScanScope::AllFixed, L"", L"", {fixed, usb});
    Check(all.size() == 1 && all[0] == L"C:\\", L"all-local-disks uses fixed volumes only");
    auto drive = app::DuplicateScanSession::ResolveRoots(
        app::DuplicateScanScope::Drive, L"", L"E:\\", {fixed, usb});
    Check(drive.size() == 1 && drive[0] == L"E:\\", L"drive scope uses the selected root");
    auto folder = app::DuplicateScanSession::ResolveRoots(
        app::DuplicateScanScope::Folder, L"C:\\Windows", L"", {fixed, usb});
    Check(folder.size() == 1 && folder[0] == L"C:\\Windows", L"folder scope uses the folder path");

    session.generation = 1;
    session.scanning = true;
    index::ContentHit older;
    older.path = L"C:\\old.bin";
    older.name = L"old.bin";
    older.size = 100;
    older.modified = 10;
    older.group = 3;
    index::ContentHit newer;
    newer.path = L"D:\\new.bin";
    newer.name = L"new.bin";
    newer.size = 100;
    newer.modified = 20;
    newer.group = 3;
    index::ContentSearchProgress progress;
    progress.generation = 1;
    progress.done = true;
    session.ApplyUpdate(progress, {older, newer});
    Check(session.groups.size() == 1 && session.groups[0].files.size() == 2,
          L"hits with the same group become one card");
    Check(session.groups[0].keep_index == 0 &&
              session.groups[0].files[0].path == L"D:\\new.bin",
          L"default keep is the newest modified file");
    auto extra = session.FilesToDelete(0);
    Check(extra.size() == 1 && extra[0] == L"C:\\old.bin", L"FilesToDelete omits the kept file");
    session.SetKeep(0, 1);
    extra = session.FilesToDelete(0);
    Check(extra.size() == 1 && extra[0] == L"D:\\new.bin", L"SetKeep changes the file to delete");
    Check(session.AllFilesToDelete().size() == 1 && session.ExtraCount() == 1,
          L"all-extras matches the remaining copy");
    session.RemoveDeleted({L"D:\\new.bin"});
    Check(session.groups.empty(), L"groups drop when fewer than two files remain");

    app::DuplicateScanSession batched;
    batched.generation = 9;
    index::ContentSearchProgress batch_progress;
    batch_progress.generation = 9;
    batch_progress.done = false;
    index::ContentHit third = older;
    third.path = L"E:\\third.bin";
    third.name = L"third.bin";
    third.modified = 30;
    batched.ApplyUpdate(batch_progress, {older});
    Check(batched.groups.empty(), L"a partial duplicate group stays hidden until its second file");
    batched.ApplyUpdate(batch_progress, {newer});
    Check(batched.groups.size() == 1 && batched.groups[0].files.size() == 2,
          L"separate batches merge into one duplicate group");
    batched.SetKeep(0, 1);
    batched.ApplyUpdate(batch_progress, {third});
    Check(batched.groups[0].files.size() == 3 &&
              batched.groups[0].files[batched.groups[0].keep_index].path == L"C:\\old.bin",
          L"later batches preserve the chosen file to keep");

    app::DuplicateScanSession deletion;
    deletion.generation = 10;
    index::ContentSearchProgress deletion_progress;
    deletion_progress.generation = 10;
    index::ContentHit a = older;
    a.path = L"A:\\first.bin";
    a.name = L"first.bin";
    a.modified = 40;
    index::ContentHit b = older;
    b.path = L"B:\\second.bin";
    b.name = L"second.bin";
    b.modified = 30;
    index::ContentHit c = older;
    c.path = L"C:\\keeper.bin";
    c.name = L"keeper.bin";
    c.modified = 20;
    index::ContentHit d = older;
    d.path = L"D:\\last.bin";
    d.name = L"last.bin";
    d.modified = 10;
    deletion.ApplyUpdate(deletion_progress, {a, b, c, d});
    for (size_t i = 0; i < deletion.groups[0].files.size(); ++i) {
        if (deletion.groups[0].files[i].path == c.path) deletion.SetKeep(0, i);
    }
    deletion.RemoveDeleted({a.path});
    const auto kept_after_delete = deletion.FilesToDelete(0);
    Check(deletion.groups[0].files[deletion.groups[0].keep_index].path == c.path &&
              std::find(kept_after_delete.begin(), kept_after_delete.end(), c.path) == kept_after_delete.end(),
          L"deleting before the keeper preserves keeper identity");

    app::DuplicateScanSession reforming;
    reforming.generation = 11;
    index::ContentSearchProgress reform_progress;
    reform_progress.generation = 11;
    reforming.ApplyUpdate(reform_progress, {older, newer});
    reforming.RemoveDeleted({older.path});
    reforming.ApplyUpdate(reform_progress, {third});
    Check(reforming.groups.size() == 1 && reforming.groups[0].files.size() == 2 &&
              std::any_of(reforming.groups[0].files.begin(), reforming.groups[0].files.end(),
                          [&](const app::DuplicateFile& file) { return file.path == newer.path; }),
          L"a surviving file reforms its group after a later scan hit");

    app::DuplicateScanSession epoch;
    epoch.generation = 1;
    epoch.ApplyUpdate(progress, {older, newer});
    Check(epoch.result_epoch > 0, L"results bump the view epoch");
    const uint64_t after_hits = epoch.result_epoch;
    epoch.SetKeep(0, 1);
    Check(epoch.result_epoch > after_hits, L"keep changes bump the view epoch");
    const uint64_t after_keep = epoch.result_epoch;
    epoch.SetKeep(0, 1);
    Check(epoch.result_epoch == after_keep, L"unchanged keep leaves the view epoch");
    epoch.RemoveDeleted({L"D:\\new.bin"});
    Check(epoch.result_epoch > after_keep, L"deletes bump the view epoch");
    const uint64_t after_delete = epoch.result_epoch;
    epoch.ResetResults();
    Check(epoch.result_epoch > after_delete && epoch.groups.empty(),
          L"reset bumps the view epoch");

    wprintf(L"%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
