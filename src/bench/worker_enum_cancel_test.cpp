#define PULSE_WORKER_BATCH_TEST
#include "../app/app_worker.cpp"
#include <cstdio>
static HANDLE blocked, release_io, delivered;
static std::atomic<int> block_count{0}, callbacks{0};
namespace pulse::fs {
// Providers are fixtures; no real phone, Shell or network data is touched.
bool IsDevicePath(const std::wstring& path) { return path.starts_with(L"pulse:device:"); }
std::wstring FormatDevicePath(const DevicePath&) { throw std::runtime_error("unexpected device fixture"); }
DeviceWorker::DeviceWorker(uint32_t) {}
DeviceWorker::~DeviceWorker() = default;
uint64_t WatchClock() noexcept { return GetTickCount64(); }
void WaitForStartingWatch(const std::wstring&, DWORD, DWORD) {}
bool IsVirtualPath(const std::wstring& p) { return p.starts_with(L"pulse:"); }
bool IsUncPath(const std::wstring& p) { return p.starts_with(L"\\\\"); }
DWORD ReadReparseTag(const std::wstring&) { return 0; }
void EnumerateDirectory(const std::wstring& path, std::vector<DirEntry>&, const std::atomic_bool*) {
    if (path.find(L"blocked") != std::wstring::npos) {
        ++block_count;
        SetEvent(blocked);
        WaitForSingleObject(release_io, INFINITE);
    }
}
void EnumerateRecycleBin(std::vector<DirEntry>&, RecycleBinInfo*, const std::function<bool()>& cancelled, bool) {
    SetEvent(blocked);
    const uint64_t deadline = GetTickCount64() + 2000;
    while (!cancelled() && GetTickCount64() < deadline) Sleep(1);
    if (cancelled()) SetEvent(release_io);
}
bool QueryDirectoryIdentity(const std::wstring&, DirectoryIdentity&) { return true; }
NetSnapshotWrite BeginNetSnapshotWrite(const std::wstring&) { return {}; }
bool SaveNetSnapshot(const NetSnapshotWrite&, const SnapshotPtr&) { return true; }
}
namespace pulse::app {
void RefreshDriveEjectable(const std::wstring&, uint8_t) {}
std::vector<ThisPcLauncher> CurrentThisPcLaunchers() { return {}; }
DeviceRegistry::DeviceRegistry() = default;
DeviceRegistry& DeviceRegistry::Instance() { static DeviceRegistry fixture; return fixture; }
std::vector<fs::DeviceInfo> DeviceRegistry::Devices() const { return {}; }
fs::DeviceError DeviceRegistry::ListFolder(const std::wstring&, std::vector<fs::DirEntry>&,
                                          const std::function<bool()>& cancelled) {
    ++block_count;
    SetEvent(blocked);
    WaitForSingleObject(release_io, 4000);
    return cancelled() ? fs::DeviceError::Cancelled : fs::DeviceError::None;
}
FolderSortMode DefaultFolderSortMode() noexcept { return FolderSortMode::FoldersFirst; }
ScopedFolderSortMode::ScopedFolderSortMode(FolderSortMode) noexcept : previous_(0) {}
ScopedFolderSortMode::~ScopedFolderSortMode() = default;
ScopedMediaSortFolder::ScopedMediaSortFolder(const std::wstring&) noexcept : previous_(nullptr) {}
ScopedMediaSortFolder::~ScopedMediaSortFolder() = default;
std::wstring FindGitRoot(const std::wstring&) { return {}; }
void ResolveLinksInPlace(const std::wstring&, std::vector<fs::DirEntry>&, const std::function<bool()>&) {}
ScopedEntryGrouping::ScopedEntryGrouping(int, const std::wstring&) {}
ScopedEntryGrouping::~ScopedEntryGrouping() = default;
bool EntryLess(const fs::DirEntry&, const fs::DirEntry&, ui::SortColumn, ui::SortDirection) { return false; }
void SortEntriesBySize(std::vector<fs::DirEntry>&, ui::SortDirection, const FolderSizeLookup&, const std::function<void()>&) {}
void SortEntries(std::vector<fs::DirEntry>& entries, ui::SortColumn col, ui::SortDirection dir, const std::function<void()>& tick) {
    std::sort(entries.begin(), entries.end(), [&](const fs::DirEntry& a, const fs::DirEntry& b) { if (tick) tick(); return EntryLess(a, b, col, dir); });
}
}
namespace pulse::app::startup_trace {
void Mark(const char*) noexcept {}
}
namespace pulse::diagnostics::runtime {
bool Enabled() noexcept { return false; }
void Event(const char*, std::initializer_list<Field>, Level) noexcept {}
}
static int failures = 0;
static void Check(bool ok, const char* label) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", label); failures += !ok; }
static bool Drained() {
    for (int i = 0; i < 1000 && pulse::fs::active_network_enumerations; ++i) Sleep(2);
    return pulse::fs::active_network_enumerations == 0;
}
int main(int argc, char** argv) {
    using namespace pulse;
    blocked = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    release_io = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    delivered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (argc == 2 && std::string_view(argv[1]) == "--folder-permission") {
        using Action = app::FolderPermission::Action;
        app::FolderPermission permission;
        Check(permission.OnDenied(1, true, false) == Action::ShowBanner, "restore cannot request authorization");
        permission.interactive = 2;
        Check(permission.OnDenied(2, true, false) == Action::PromptIfNeeded, "explicit foreground retry may request authorization");
        Check(permission.OnDenied(2, false, false) == Action::ShowBanner &&
              permission.OnDenied(3, true, false) == Action::ShowBanner, "inactive pane and later refresh cannot prompt");
        permission.authorizing = 4;
        Check(permission.InFlight(4) && !permission.InFlight(0) && !permission.InFlight(5),
              "only the pending authorized generation is protected from refresh");
        permission.authorized_snapshot = true;
        Check(permission.OnDenied(5, false, true) == Action::ReuseOnly &&
              permission.OnDenied(5, true, false) == Action::ShowBanner, "passive reuse is limited to the same snapshot");

        for (const bool obsolete : {false, true}) {
            ResetEvent(blocked); ResetEvent(release_io); ResetEvent(delivered);
            app::WorkResult result{};
            app::WorkerPool worker;
            worker.Start([&](app::WorkResult done) {
                result = std::move(done);
                SetEvent(delivered);
            });
            const auto gen = worker.Refresh(L"C:\\fixture", ui::SortColumn::Name, ui::SortDirection::Asc,
                0, nullptr, app::FolderSortMode::FoldersFirst, [](auto&, const auto&) {
                    SetEvent(blocked);
                    WaitForSingleObject(release_io, 4000);
                    return HRESULT_FROM_WIN32(ERROR_CANCELLED);
                });
            Check(WaitForSingleObject(blocked, 2000) == WAIT_OBJECT_0, "worker reached the authorization callback");
            if (obsolete) worker.CancelGeneration(gen);
            SetEvent(release_io);
            if (!obsolete) WaitForSingleObject(delivered, 2000);
            worker.Stop();
            if (obsolete)
                Check(WaitForSingleObject(delivered, 0) == WAIT_TIMEOUT, "navigation away suppresses the obsolete result");
            else
                Check(result.generation == gen && result.authorized_listing && result.error && !result.cancelled &&
                      result.listing_error == ERROR_CANCELLED && !result.snapshot, "dismissing authorization completes the live listing");
        }
        CloseHandle(blocked); CloseHandle(release_io); CloseHandle(delivered);
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--portable") {
        for (bool cancel_first : {false, true}) {
            ResetEvent(blocked); ResetEvent(release_io); ResetEvent(delivered);
            block_count = 0;
            std::mutex completed_mu;
            std::vector<uint64_t> completed;
            app::WorkerPool worker;
            worker.Start([&](app::WorkResult result) {
                { std::lock_guard lk(completed_mu); completed.push_back(result.generation); }
                SetEvent(delivered);
            });
            constexpr auto path = L"pulse:device:fixture\\Storage\\DCIM";
            const auto first = worker.Refresh(path, ui::SortColumn::Name, ui::SortDirection::Asc);
            Check(WaitForSingleObject(blocked, 2000) == WAIT_OBJECT_0, "first device tab waits at provider");
            const auto second = worker.Refresh(path, ui::SortColumn::Name, ui::SortDirection::Asc);
            if (cancel_first) worker.CancelGeneration(first);
            SetEvent(release_io);
            const auto deadline = GetTickCount64() + 2000;
            while (GetTickCount64() < deadline) {
                { std::lock_guard lk(completed_mu); if (completed.size() >= (cancel_first ? 1u : 2u)) break; }
                Sleep(1);
            }
            worker.Stop();
            std::sort(completed.begin(), completed.end());
            Check(cancel_first ? completed == std::vector<uint64_t>{second}
                               : completed == std::vector<uint64_t>{first, second},
                  cancel_first ? "closing one device tab does not cancel the other"
                               : "matching device tabs both receive their own results");
        }
        CloseHandle(blocked); CloseHandle(release_io); CloseHandle(delivered);
        return failures ? 1 : 0;
    }
    {
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) { ++callbacks; });
        const auto gen = worker.Refresh(L"pulse:recycle", ui::SortColumn::Name, ui::SortDirection::Asc);
        Check(WaitForSingleObject(blocked, 2000) == WAIT_OBJECT_0, "recycle listing starts on navigation worker");
        worker.CancelGeneration(gen);
        Check(WaitForSingleObject(release_io, 1000) == WAIT_OBJECT_0, "recycle provider observes cancelled navigation");
        worker.Stop();
        Check(callbacks == 0, "obsolete recycle snapshot is not delivered");
    }
    ResetEvent(blocked); ResetEvent(release_io);
    if (argc == 2 && std::string_view(argv[1]) == "--recycle") {
        CloseHandle(blocked); CloseHandle(release_io); CloseHandle(delivered);
        return failures ? 1 : 0;
    }
    {
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) { ++callbacks; SetEvent(delivered); });
        auto generation = worker.Refresh(L"\\\\server\\blocked", ui::SortColumn::Name, ui::SortDirection::Asc);
        Check(WaitForSingleObject(blocked, 2000) == WAIT_OBJECT_0, "WorkerPool reaches blocked enumeration");
        worker.CancelGeneration(generation);
        worker.Refresh(L"C:\\healthy", ui::SortColumn::Name, ui::SortDirection::Asc);
        Check(WaitForSingleObject(delivered, 1000) == WAIT_OBJECT_0, "replacement navigation completes while old provider blocked");
        const auto start = GetTickCount64();
        worker.Stop();
        Check(GetTickCount64() - start < 1000, "Stop returns while provider ignores cancellation");
        Check(callbacks == 1, "only replacement result delivered");
    }
    SetEvent(release_io);
    Check(Drained(), "provider retires safely after WorkerPool destruction");
    Check(callbacks == 1, "late completion cannot call destroyed pool");
    ResetEvent(release_io); ResetEvent(blocked); ResetEvent(delivered);
    callbacks = 0; block_count = 0;
    {
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) { ++callbacks; SetEvent(delivered); });
        for (int i = 0; i < 4; ++i)
            worker.Refresh(L"\\\\server\\blocked" + std::to_wstring(i), ui::SortColumn::Name, ui::SortDirection::Asc);
        const auto waiting = GetTickCount64();
        const unsigned expected = std::min(4u, std::max(2u, std::thread::hardware_concurrency())) - 1;
        while (block_count < static_cast<int>(expected) && GetTickCount64() - waiting < 2000) Sleep(2);
        Check(block_count == static_cast<int>(expected), "network concurrency reserves one navigation worker");
        worker.Refresh(L"C:\\healthy", ui::SortColumn::Name, ui::SortDirection::Asc);
        Check(WaitForSingleObject(delivered, 1000) == WAIT_OBJECT_0, "queued local navigation bypasses blocked UNC workers");
        const auto start = GetTickCount64();
        worker.Stop();
        Check(GetTickCount64() - start < 1000, "Stop cancels concurrent and queued generations");
    }
    SetEvent(release_io);
    Check(Drained() && callbacks == 1, "concurrent late results discarded and reclaimed");
    Check(app::raw_listing_batches_created == 0, "single-presentation requests retain direct move without shared batch copies");
    {
        wchar_t current[MAX_PATH]{};
        GetCurrentDirectoryW(ARRAYSIZE(current), current);
        const wchar_t marked[] = {fs::DriveLetterOf(current), 0};
        SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", L"worker-enumeration-fixture");
        SetEnvironmentVariableW(L"PULSE_TEST_REMOTE_LIKE_DRIVES", marked);
        const std::wstring remote_root = std::wstring(marked) + L":\\";
        Check(fs::IsRemoteLikeDrive(remote_root), "fixture marks a drive as remote-like without a live share");
        ResetEvent(release_io); ResetEvent(blocked); ResetEvent(delivered);
        callbacks = 0; block_count = 0;
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) { ++callbacks; SetEvent(delivered); });
        std::vector<uint64_t> generations;
        for (int i = 0; i < 4; ++i)
            generations.push_back(worker.Refresh(remote_root + L"blocked" + std::to_wstring(i),
                ui::SortColumn::Name, ui::SortDirection::Asc));
        const unsigned expected = std::min(4u, std::max(2u, std::thread::hardware_concurrency())) - 1;
        const auto waiting = GetTickCount64();
        while (block_count < static_cast<int>(expected) && GetTickCount64() - waiting < 2000) Sleep(2);
        Check(fs::active_network_enumerations == expected && fs::active_local_enumerations == 0,
              "mapped/cloud enumeration uses network quota and reserves local capacity");
        // The provider is a stub: this unmarked path succeeds without touching a disk.
        worker.Refresh(L"local-healthy", ui::SortColumn::Name, ui::SortDirection::Asc);
        Check(WaitForSingleObject(delivered, 1000) == WAIT_OBJECT_0,
              "local navigation bypasses blocked mapped/cloud requests");
        for (auto generation : generations) worker.CancelGeneration(generation);
        const auto start = GetTickCount64();
        worker.Stop();
        Check(GetTickCount64() - start < 1000, "mapped/cloud cancellation stops without waiting for provider");
        SetEvent(release_io);
        Check(Drained() && callbacks == 1, "mapped/cloud late results are discarded after cancellation");
        SetEnvironmentVariableW(L"PULSE_TEST_REMOTE_LIKE_DRIVES", nullptr);
        SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr);
    }
    for (const bool supersede : {false, true}) {
        ResetEvent(release_io); ResetEvent(blocked); callbacks = 0; block_count = 0;
        HANDLE gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<unsigned> parked{0};
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) { ++callbacks; });
        const unsigned count = std::min(4u, std::max(2u, std::thread::hardware_concurrency()));
        for (unsigned i = 0; i < count; ++i) worker.EnqueueIo([&] { ++parked; WaitForSingleObject(gate, 5000); });
        const auto deadline = GetTickCount64() + 2000;
        while (parked < count && GetTickCount64() < deadline) Sleep(1);
        Check(parked == count, "all workers parked to form deterministic request batch");
        const auto first = worker.Refresh(L"C:\\blocked", ui::SortColumn::Name, ui::SortDirection::Asc);
        worker.Refresh(L"C:\\blocked", ui::SortColumn::Size, ui::SortDirection::Desc);
        if (supersede) worker.Refresh(L"C:\\blocked", ui::SortColumn::Name, ui::SortDirection::Asc);
        SetEvent(gate);
        Check(WaitForSingleObject(blocked, 2000) == WAIT_OBJECT_0, "shared provider starts");
        if (!supersede) worker.CancelGeneration(first);
        SetEvent(release_io);
        const int expected_callbacks = supersede ? 2 : 1;
        const auto finished = GetTickCount64() + 3000;
        while (callbacks < expected_callbacks && GetTickCount64() < finished) Sleep(1);
        worker.Stop();
        Check(callbacks == expected_callbacks, "cancel one subscriber preserves other presentation");
        Check(block_count == (supersede ? 2 : 1), "same-key refresh starts fresh batch; different presentations share enumeration");
        CloseHandle(gate);
    }
    Check(app::raw_listing_batches_created == 2, "shared batch allocated only when second compatible presentation queues");
    {
        // Priority I/O (used by extension settings_get/set) must run ahead of queued navigation
        // and bulk I/O tasks so cold-start activity cannot starve extension settings loads.
        HANDLE gate = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE priority_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::atomic<unsigned> parked{0};
        std::atomic<int> bulk_ran{0};
        std::atomic<bool> priority_ran_before_bulk{false};
        app::WorkerPool worker;
        worker.Start([](app::WorkResult) {});
        const unsigned count = std::min(4u, std::max(2u, std::thread::hardware_concurrency()));
        for (unsigned i = 0; i < count; ++i) worker.EnqueueIo([&] { ++parked; WaitForSingleObject(gate, 5000); });
        const auto deadline = GetTickCount64() + 2000;
        while (parked < count && GetTickCount64() < deadline) Sleep(1);
        Check(parked == count, "all workers parked before priority I/O ordering check");
        for (int i = 0; i < 8; ++i) {
            worker.EnqueueIo([&] {
                Sleep(15);
                ++bulk_ran;
            });
        }
        const bool queued = worker.EnqueuePriorityIo([&] {
            priority_ran_before_bulk.store(bulk_ran.load() == 0);
            SetEvent(priority_done);
        });
        SetEvent(gate);
        Check(queued && WaitForSingleObject(priority_done, 2000) == WAIT_OBJECT_0 && priority_ran_before_bulk.load(),
              "EnqueuePriorityIo preempts queued bulk I/O tasks");
        worker.Stop();
        CloseHandle(gate);
        CloseHandle(priority_done);
    }
    CloseHandle(blocked); CloseHandle(release_io); CloseHandle(delivered);
    return failures ? 1 : 0;
}
