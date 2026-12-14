#include "../index/content_search_client.h"
#include "../index/content_scope.h"
#include "../index/content_config_storage.h"
#include "../index/index_feed.h"
#include "../index/content_instant_session.h"
#include "../index/content_search_protocol.h"
#include "../index/content_folders.h"
#include "../index/content_change_tracker.h"
#include "../app/search_response.h"
#include "../../third_party/sqlite/sqlite3.h"
#include <thread>
#include <filesystem>
#include <fstream>
#include <map>
#include <tlhelp32.h>
#include <cstdio>

namespace pulse::index {
struct ContentRefreshTestPeer {
    static void QueueAfterWorkerRetirement(ContentSearchClient& client, uint64_t session, uint64_t generation) {
        client.generation_ = generation;
        client.current_sessions_[session] = generation;
        ContentSearchUpdate update;
        update.progress.generation = generation;
        update.progress.done = true;
        client.updates_.push_back(std::move(update));
    }
};
}

namespace {
using namespace pulse::index;
int failures = 0;
DWORD fixture_host = 0;
void Check(bool ok, const char* message) { printf("[%s] %s\n", ok ? "PASS" : "FAIL", message); fflush(stdout); if (!ok) ++failures; }
void Write(const std::filesystem::path& file, const char* body) { std::ofstream(file, std::ios::binary | std::ios::trunc) << body; }
template<class F> bool Await(F ready, DWORD timeout = 5000) {
    const auto until = GetTickCount64() + timeout;
    do { if (ready()) return true; Sleep(10); } while (GetTickCount64() < until);
    return ready();
}
std::vector<DWORD> Children() {
    std::vector<DWORD> ids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{sizeof(entry)};
    if (snapshot != INVALID_HANDLE_VALUE) {
        if (Process32FirstW(snapshot, &entry)) do {
            if (entry.th32ParentProcessID == GetCurrentProcessId() && entry.th32ProcessID != fixture_host && _wcsicmp(entry.szExeFile, L"Pulse.Content.exe") == 0) ids.push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
        CloseHandle(snapshot);
    }
    return ids;
}
uint64_t Cpu() {
    FILETIME c{}, e{}, k{}, u{}; GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    return ((uint64_t{k.dwHighDateTime} << 32) | k.dwLowDateTime) + ((uint64_t{u.dwHighDateTime} << 32) | u.dwLowDateTime);
}
}
int RunInstantGapTests(const std::filesystem::path& base) {
    const auto root = base / L"gap-files", logs = base / L"gap-logs";
    std::filesystem::create_directories(root);
    std::filesystem::create_directories(base / L"gap-profile");
    SetEnvironmentVariableW(L"PULSE_CONTENT_TIMING_DIR", logs.c_str());
    const auto changed = root / L"changed.txt";
    Write(changed, "new content");
    ContentIndex index((base / L"gap-profile" / L"content.sqlite").wstring(), ContentAgentMode::Instant);
    ContentIndexConfig config; config.roots = {{root.wstring()}};
    const bool configured = index.Configure(config);
    Check(configured, "gap fixture config is isolated and has no body writer");
    if (!configured) return 1;
    struct Case { const char* name; ContentSubscriptionFailure source; bool later; int queued; DWORD scan_error; };
    const Case cases[]{
        {"full queue duplicate", ContentSubscriptionFailure::FeedGap, false, 4096, 0},
        {"4097 unique paths", ContentSubscriptionFailure::QueueOverflow, false, 4097, 0},
        {"initial feed connection", ContentSubscriptionFailure::FeedConnect, false, 2, 0},
        {"initial feed not ready", ContentSubscriptionFailure::FeedNotReady, false, 2, 0},
        {"initial feed gap", ContentSubscriptionFailure::FeedGap, false, 2, 0},
        {"subsequent feed gap", ContentSubscriptionFailure::FeedGap, true, 2, 0},
        {"watch overflow", ContentSubscriptionFailure::WatchOverflow, true, 2, 0},
        {"watch not ready", ContentSubscriptionFailure::WatchNotReady, false, 2, 0},
        {"partial scan and feed gap", ContentSubscriptionFailure::FeedGap, true, 2, ERROR_NOT_SUPPORTED},
    };
    uint64_t generation = 991000;
    for (const auto& item : cases) {
        printf("GAP_CASE %s\n", item.name);
        ContentSearchRequest request;
        request.generation = ++generation; request.root = root.wstring();
        request.needle = L"private-gap-query"; request.task_scan = request.subscribe = request.paged_results = true;
        ContentSearchSession session(request, nullptr, 0);
        std::atomic<bool> cancel{false};
        ContentInstantSessionHooks hooks;
        ContentInstantSessionHooks::Enqueue enqueue;
        ContentInstantSessionHooks::Fail fail;
        auto signal = [&] {
            enqueue((root / L"gone-0.txt").wstring(), false);
            enqueue(changed.wstring(), false);
            for (int i = 2; i < item.queued; ++i) enqueue((root / (L"gone-" + std::to_wstring(i) + L".txt")).wstring(), false);
            if (item.queued == 4096) enqueue((root / L"gone-0.txt").wstring(), true);
            if (item.source != ContentSubscriptionFailure::QueueOverflow) fail(item.source, ERROR_NOTIFY_ENUM_DIR);
        };
        hooks.arm = [&](auto notify, auto error) { enqueue = std::move(notify); fail = std::move(error); if (!item.later) signal(); };
        size_t full_scans = 0, local_scans = 0;
        bool only_known_paths = true;
        hooks.search = [&](const auto& query, const auto&, auto deliver) {
            ContentSearchProgress progress; progress.generation = query.generation; progress.done = true;
            std::vector<ContentHit> hits;
            if (query.candidate_paths.empty()) {
                ++full_scans; progress.scanned_files = progress.total_files = 2; progress.error = item.scan_error;
                hits.push_back({(root / L"gone-0.txt").wstring(), L"gone-0.txt"});
                hits.push_back({(root / L"kept.txt").wstring(), L"kept.txt"});
            } else {
                ++local_scans; only_known_paths &= query.candidate_paths == std::vector<std::wstring>{changed.wstring()};
                hits.push_back({changed.wstring(), L"changed.txt"});
            }
            const bool accepted = deliver(progress, std::move(hits));
            if (query.candidate_paths.empty() && item.later) signal();
            return accepted;
        };
        std::shared_ptr<ContentResultStore> original, current;
        ContentSearchProgress initial, paused;
        bool known_updates_before_pause = false;
        RunInstantContentSession(index, request, cancel, [&](const auto& progress, auto hits) {
            ContentSearchUpdate raw; raw.progress = progress; raw.hits = std::move(hits);
            auto update = session.Accept(std::move(raw));
            if (!update) return true;
            current = update->results;
            if (!progress.delta && progress.done) { initial = progress; original = current; }
            if (progress.subscription_error) {
                paused = progress;
                known_updates_before_pause = current && current->Count() == 2 && local_scans == 1;
            }
            return true;
        }, &hooks);
        Check(full_scans == 1 && local_scans == 1 && only_known_paths,
            "one initial scan; backlog reads only the known changed file");
        Check(paused.subscription_error == ERROR_NOTIFY_ENUM_DIR && paused.subscription_failure == item.source &&
            !paused.live && paused.delta && paused.done && !paused.error,
            "subscription failure keeps its exact source separate from the scan error");
        Check(initial.error == item.scan_error && initial.scanned_files == 2 && initial.total_files == 2 &&
            original == current && known_updates_before_pause,
            "known deletion/addition are applied before pausing without replacing initial results or counts");
        pulse::ipc::PayloadWriter writer; content::PutSubscriptionStatus(writer, paused);
        pulse::ipc::PayloadReader reader(writer.data().data(), writer.data().size());
        ContentSearchProgress decoded;
        Check(content::GetSubscriptionStatus(reader, decoded) && decoded.subscription_error == paused.subscription_error &&
            decoded.subscription_failure == item.source, "subscription status survives the production protocol fields");
    }
    ContentInstantSessionHooks hooks;
    hooks.arm = [](auto, auto) {};
    std::atomic<bool> cancel{false}, started{false}, exited{false};
    hooks.search = [&](const auto& request, const auto&, auto callback) {
        ContentSearchProgress progress; progress.generation = request.generation; progress.done = true;
        const bool accepted = callback(progress, {}); started = true; return accepted;
    };
    ContentSearchRequest request; request.generation = ++generation; request.subscribe = true;
    std::thread active([&] { RunInstantContentSession(index, request, cancel, [](const auto&, auto) { return true; }, &hooks); exited = true; });
    Check(Await([&] { return started.load(); }), "subscribed fixture reaches its idle wait");
    const auto stop_started = GetTickCount64(); cancel = true;
    const bool stopped = Await([&] { return exited.load(); }, 2000);
    active.join();
    Check(stopped && GetTickCount64() - stop_started < 2000, "cancellation interrupts a paused notification wait within two seconds");
    size_t log_rows = 0;
    bool private_text = false, phases = false;
    for (const auto& entry : std::filesystem::directory_iterator(logs)) {
        std::ifstream input(entry.path());
        for (std::string line; std::getline(input, line); ) {
            ++log_rows;
            private_text |= line.find("private-gap-query") != std::string::npos || line.find("changed.txt") != std::string::npos;
            phases |= line.find("\"during_initial_scan\":false") != std::string::npos;
        }
    }
    Check(log_rows == std::size(cases) && !private_text && phases,
        "bounded default subscription diagnostics distinguish phases without query text or paths");
    return failures ? 1 : 0;
}
int RunInstantReconcileAudit(const std::filesystem::path& base) {
    const auto root = base / L"reconcile-files";
    std::filesystem::create_directories(root / L"imported");
    Write(root / L"changed.txt", "new marker"); Write(root / L"imported" / L"child.txt", "new marker");
    SetEnvironmentVariableW(L"PULSE_CONTENT_TIMING_DIR", (base / L"reconcile-logs").c_str());
    std::filesystem::create_directories(base / L"reconcile-profile");
    ContentIndex index((base / L"reconcile-profile" / L"content.sqlite").wstring(), ContentAgentMode::Instant);
    ContentIndexConfig config; config.roots = {{root.wstring()}};
    // This isolated test runs below the build tree, which the default user policy excludes.
    config.excluded_directories.clear();
    const bool configured = index.Configure(config);
    Check(configured, "configure isolated reconciliation fixture");
    if (!configured) return 1;
    for (int scenario = 0; scenario < 5; ++scenario) {
        const bool imported = scenario == 2;
        const bool permanent = scenario == 3;
        const bool cancel_retry = scenario == 4;
        const auto changed = imported ? root / L"imported" / L"child.txt" : root / L"changed.txt";
        ContentSearchRequest request; request.root = root.wstring(); request.generation = 993000 + scenario;
        request.task_scan = request.subscribe = request.paged_results = true;
        ContentSearchSession session(request, nullptr, 0);
        std::atomic<bool> cancelled = false;
        ContentInstantSessionHooks hooks;
        int attempts = 0, notifications = 0, full_scans = 0, delta_scans = 0;
        hooks.arm = [&](auto enqueue, auto) {
            ++notifications; enqueue((imported ? root / L"imported" : changed).wstring(), imported);
        };
        hooks.attributes = [&](const std::wstring& path) {
            if (ContentScopeKey(path) == ContentScopeKey(changed.wstring())) {
                ++attempts;
                if (permanent || attempts == 1) {
                    if (cancel_retry) cancelled = true;
                    SetLastError(ERROR_ACCESS_DENIED); return DWORD{INVALID_FILE_ATTRIBUTES};
                }
            }
            return GetFileAttributesW(path.c_str());
        };
        hooks.search = [&](const auto& query, const auto&, auto deliver) {
            ContentSearchProgress progress; progress.generation = query.generation; progress.done = true;
            ContentHit hit;
            if (query.candidate_paths.empty()) { ++full_scans; hit.path = scenario == 0 ? changed.wstring() : (root / L"kept.txt").wstring(); }
            else { ++delta_scans; hit.path = query.candidate_paths.front(); hit.size = 99; }
            hit.name = std::filesystem::path(hit.path).filename().wstring();
            return deliver(progress, {std::move(hit)});
        };
        bool updated = false, paused = false; std::shared_ptr<ContentResultStore> original, current;
        std::atomic<bool> completed = false;
        std::jthread watchdog([&] {
            for (int i = 0; i < 50 && !completed; ++i) Sleep(100);
            if (!completed) cancelled = true;
        });
        RunInstantContentSession(index, request, cancelled, [&](const auto& progress, auto hits) {
            updated |= progress.delta && !hits.empty() && hits.front().size == 99;
            ContentSearchUpdate raw; raw.progress = progress; raw.hits = std::move(hits);
            if (const auto update = session.Accept(std::move(raw))) {
                current = update->results;
                if (!progress.delta) original = current;
            }
            if (progress.subscription_error) {
                paused = progress.subscription_error == ERROR_ACCESS_DENIED && !progress.live &&
                    progress.subscription_failure == ContentSubscriptionFailure::Reconcile;
                pulse::ipc::PayloadWriter writer; content::PutSubscriptionStatus(writer, progress);
                pulse::ipc::PayloadReader reader(writer.data().data(), writer.data().size()); ContentSearchProgress decoded;
                Check(content::GetSubscriptionStatus(reader, decoded) && decoded.subscription_failure == ContentSubscriptionFailure::Reconcile,
                      "reconciliation pause reason survives protocol");
            }
            if (updated) cancelled = true;
            return true;
        }, &hooks);
        completed = true;
        printf("RECONCILE scenario=%d attempts=%d full=%d delta=%d updated=%d paused=%d\n",
            scenario, attempts, full_scans, delta_scans, updated, paused);
        Check(notifications == 1 && full_scans == 1, "single change notification never triggers a second full-scope scan");
        if (permanent) Check(paused && attempts == 3 && delta_scans == 0 && original == current && current->RawCount() == 1,
                            "permanent metadata failure pauses after three attempts and retains original rows");
        else if (cancel_retry) Check(attempts == 1 && delta_scans == 0, "cancellation ends metadata retry without consuming a later update");
        else Check(updated && !paused && attempts == 2 && delta_scans == 1,
                   "existing/new/imported match recovers after one metadata failure without another notification");
    }
    return failures ? 1 : 0;
}

int RunInstantScopeResumeTest(const std::filesystem::path& base) {
    const auto profile = base / L"scope-profile";
    std::filesystem::create_directories(profile);
    SetEnvironmentVariableW(L"LOCALAPPDATA", profile.c_str());
    ContentSearchClient client;
    client.Start(nullptr, 0, ContentAgentMode::Instant);
    Check(Await([&] { return client.ConfigurationReady(); }), "scope configuration loads");
    VolumeInfo volume; volume.mount_point = L"C:\\"; volume.supported = true;
    auto disabled = SharedContentScope(client.GetConfig(), {volume}, {L"C:\\excluded"});
    client.Configure(disabled);
    Check(Await([&] { return config_storage::SameConfig(client.GetConfig(), disabled); }),
        "disabled drive and exclusion reach content configuration");
    client.Suspend();
    volume.enabled = true;
    auto enabled = SharedContentScope(disabled, {volume}, {});
    client.Configure(enabled);
    Check(Await([&] { return config_storage::SameConfig(client.GetConfig(), enabled); }),
        "re-enabled drive and cleared exclusions synchronize after suspension");
    Check(config_storage::SameConfig(LoadContentIndexConfig(), enabled), "restored scope is persisted");
    Check(Children().empty(), "scope synchronization does not launch a content agent");
    client.Stop();
    return failures ? 1 : 0;
}

// Workers already retired; two tabs still have terminal notifications queued.
bool VerifyClosedInstantQueue() {
    ContentSearchClient client;
    ContentRefreshTestPeer::QueueAfterWorkerRetirement(client, 11, 101);
    ContentRefreshTestPeer::QueueAfterWorkerRetirement(client, 12, 102);
    client.CancelIfCurrent(12, 101); // An old close must not retire the newer generation.
    client.Cancel(12);
    ContentSearchUpdate update;
    return client.TakeUpdate(update) && update.progress.generation == 101 && update.progress.done &&
        !client.TakeUpdate(update);
}

static sqlite3_int64 FolderEpoch(const std::filesystem::path& database, const std::filesystem::path& file) {
    const auto name = database.u8string();
    sqlite3* db = nullptr;
    sqlite3_stmt* row = nullptr;
    sqlite3_int64 epoch = -1;
    if (sqlite3_open_v2(reinterpret_cast<const char*>(name.c_str()), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT epoch FROM documents WHERE path=?1", -1, &row, nullptr) == SQLITE_OK &&
        sqlite3_bind_text16(row, 1, file.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
        sqlite3_step(row) == SQLITE_ROW) epoch = sqlite3_column_int64(row, 0);
    sqlite3_finalize(row);
    sqlite3_close(db);
    return epoch;
}

static int CheckFolderCache(ContentSearchClient& client, const std::filesystem::path& files) {
    using pulse::app::SearchInputDelay;
    Check(SearchInputDelay(false, 4, false) < 50 && SearchInputDelay(true, 4, true) < 50 &&
        SearchInputDelay(true, 4, false) > SearchInputDelay(true, 4, true) &&
        SearchInputDelay(true, 1, false) > SearchInputDelay(true, 4, false), "local lookups start before broad scans");
    const auto config = client.GetConfig();
    const auto db = FolderDatabasePath();
    Check(!std::filesystem::exists(db) && !client.HasContentFolder(files.wstring()), "no elected folder database before opt-in");
    auto restricted = config;
    restricted.excluded_paths.push_back((files / L"private").wstring());
    Check(!FolderAuthorized(restricted, (files / L"private" / L"inner").wstring()) &&
        !FolderAuthorized(restricted, (files.wstring() + L"-sibling")) &&
        !FolderAuthorized(restricted, L"C:\\"), "folder cache honors exclusions, component boundaries and no entire drive");
    client.SetContentFolders(config);
    const bool built = Await([&] {
        const auto status = client.GetStatus();
        return status.indexed_files == 130 && !status.indexing && !status.error && Children().empty();
    }, 30000);
    Check(built && client.HasContentFolder((files / L"parent").wstring()), "explicit folder build exits and records only the requested scope");
    if (!built) return 1;
    ContentIndexStatus initial;
    Check(config_storage::ReadStatusFile(db, initial), "record the completed folder revision before the first search");
    ContentSearchRequest query;
    query.session_id = 73; query.generation = 100; query.root = files.wstring();
    query.task_scan = true;
    {
        auto tracker = std::make_shared<ContentChangeTracker>();
        ContentIndex local(db, ContentAgentMode::Instant);
        local.BindChangeTracker(tracker);
        local.UseFolderCache(db, [](const auto&) {});
        auto request = query;
        request.needle = L"instant_marker";
        std::atomic<bool> cancelled{false};
        for (int i = 0; i < 3; ++i) {
            ++request.generation;
            size_t count = 0;
            const bool ok = local.SearchTask(request, cancelled, [&](const auto&, auto hits) {
                count += hits.size();
                return true;
            });
            Check(ok && count == 1, "session reader preserves a fresh hit across successive transactions");
        }
        sqlite3* reader = tracker->TakeReader(db);
        Check(reader && sqlite3_db_readonly(reader, "main") == 1 && sqlite3_get_autocommit(reader) &&
            sqlite3_txn_state(reader, "main") == SQLITE_TXN_NONE && !tracker->TakeReader(db),
            "idle reader is read only, owns no snapshot and cannot be borrowed twice");
        if (reader) {
            sqlite3_int64 mapped = -1;
            Check(sqlite3_file_control(reader, "main", SQLITE_FCNTL_MMAP_SIZE, &mapped) == SQLITE_OK && mapped == 0,
                "idle session reader drops the mapped page budget");
            { std::lock_guard guard(tracker->mutex); tracker->KeepReader(db, reader); }
            Check(!tracker->TakeReader(db + L".other") && !tracker->TakeReader(db),
                "a database path switch discards the session reader");
            ++request.generation;
            const bool reopened = local.SearchTask(request, cancelled, [](const auto&, auto) { return true; });
            reader = tracker->TakeReader(db);
            Check(reopened && reader, "next search can open a fresh reader after discarding one");
            if (reader) { std::lock_guard guard(tracker->mutex); tracker->KeepReader(db, reader); }
        }
    }
    HANDLE exclusive = CreateFileW(db.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(exclusive != INVALID_HANDLE_VALUE, "retiring the search session releases its database handle");
    if (exclusive != INVALID_HANDLE_VALUE) CloseHandle(exclusive);
    auto search = [&](const wchar_t* word, std::vector<std::wstring> expected) {
        query.needle = word; ++query.generation;
        client.SearchAsync(query);
        std::vector<std::wstring> found;
        ContentSearchProgress final;
        const bool done = Await([&] {
            ContentSearchUpdate update;
            while (client.TakeUpdate(update)) {
                if (update.progress.generation != query.generation) continue;
                for (const auto& hit : update.hits) found.push_back(hit.name);
                if (update.progress.done) { final = update.progress; return true; }
            }
            return false;
        }, 15000);
        std::sort(found.begin(), found.end());
        Check(done && !final.error && found == expected, "interactive query agrees with current file contents");
        return final.scanned_files;
    };
    Check(search(L"instant_marker", {L"a.txt"}) == 130, "cold session reconciles files");
    const auto warm_agent = Children();
    client.CancelForReplacement(query.session_id);
    Sleep(150);
    Check(!warm_agent.empty() && warm_agent == Children(), "agent stays warm through the input debounce");
    Check(search(L"not_in_any_file", {}) == 0, "unchanged replacement has no directory supplement");
    ContentIndexStatus previous;
    Check(config_storage::ReadStatusFile(db, previous), "read the folder index revision before editing");
    Check(!Await([&] {
        ContentIndexStatus observed;
        return config_storage::ReadStatusFile(db, observed) && observed.revision != initial.revision;
    }, 1000), "unchanged cold and warm searches leave the folder writer asleep");
    const auto original = std::filesystem::last_write_time(files / L"b.txt");
    Write(files / L"b.txt", "quartz");
    std::filesystem::last_write_time(files / L"b.txt", original);
    Write(files / L"new.txt", "quartz");
    Check(search(L"quartz", {L"b.txt", L"new.txt"}) <= 2, "only the edited and added files need live checks");
    Check(Await([&] {
        ContentIndexStatus current;
        return config_storage::ReadStatusFile(db, current) && current.change_sequence > previous.change_sequence;
    }, 10000), "writer publishes the changed files");
    Check(search(L"quartz", {L"b.txt", L"new.txt"}) <= 2, "a writer commit does not invalidate unchanged files");
    std::filesystem::rename(files / L"new.txt", files / L"renamed.txt");
    search(L"quartz", {L"b.txt", L"renamed.txt"});
    query.root = (files / L"parent" / L"sub").wstring();
    search(L"absent_marker", {});
    Check(search(L"other_marker", {}) == 0, "nested folder has a warm change tracker");
    std::error_code move_error;
    std::filesystem::rename(files / L"parent", files / L"moved", move_error);
    Check(!move_error, "an active content cache does not prevent renaming an ancestor");
    query.root = files.wstring();
    client.Cancel(query.session_id);
    Check(Await([] { return Children().empty(); }), "closing the last query retires the folder agent");
    Write(files / L"b.txt", "absent");
    std::filesystem::last_write_time(files / L"b.txt", original);
    search(L"quartz", {L"renamed.txt"});
    Check(Await([] { return Children().empty(); }, 19000), "inactive completed query releases agent without closing client");
    // A result page can stay open after the agent exits. An explicit folder
    // edit must not inherit a permanent lease from this retired query.
    client.SetContentFolders({});
    Check(Await([&] { return client.GetContentFolders().roots.empty() && !client.GetStatus().indexing &&
        !client.GetStatus().error && !client.GetStatus().indexed_files; }, 10000), "can clear the cache with a retired result page open");
    Check(Await([] { return Children().empty(); }, 3500), "folder maintenance exits despite a retired result page");
    client.SetContentFolders(config);
    Check(Await([&] { const auto status = client.GetStatus();
        return status.indexed_files == 131 && !status.indexing && !status.error; }, 15000),
        "folder rebuild includes the added document");
    Check(Await([] { return Children().empty(); }, 3500), "rebuilding alone does not reactivate a retired result page");
    search(L"instant_marker", {L"a.txt"});
    std::filesystem::remove(files / L"moved" / L"sub" / L"untouched-0.txt");
    search(L"absent_marker", {});
    Check(Await([&] {
        ContentIndexStatus current;
        return config_storage::ReadStatusFile(db, current) && !current.indexing && current.indexed_files == 130;
    }, 10000), "a deletion outside the hits wakes maintenance and prunes the stale body");
    search(L"quartz", {L"renamed.txt"});
    client.Cancel(query.session_id);
    client.SetContentFolders({});
    Check(Await([&] { return client.GetContentFolders().roots.empty() && !client.GetStatus().indexing &&
        !client.GetStatus().error && !client.GetStatus().indexed_files && Children().empty(); }, 15000),
        "removing the final scope empties the cache and retires the agent");
    Check(client.GetConfig().roots.size() == 1 && std::filesystem::exists(files / L"renamed.txt"),
        "removing an index preserves files and normal search scope");
    const auto first = files / L"first" / L"one.txt", second = files / L"second" / L"two.txt";
    std::filesystem::create_directories(first.parent_path());
    std::filesystem::create_directories(second.parent_path());
    Write(first, "alpine");
    Write(second, "alpine");
    auto selected = config;
    selected.roots = {{first.parent_path().wstring()}, {second.parent_path().wstring()}};
    client.SetContentFolders(selected);
    Check(Await([&] {
        const auto status = client.GetStatus();
        return !status.indexing && !status.error && status.indexed_files == 2 && Children().empty();
    }, 15000), "two elected folders finish building before an offline edit");
    const auto before_first = FolderEpoch(db, first), before_second = FolderEpoch(db, second);
    Check(before_first > 0 && before_second > 0, "both folders have persisted scan epochs");
    const auto stamp = std::filesystem::last_write_time(first);
    Write(first, "orange");
    std::filesystem::last_write_time(first, stamp);
    query.root = files.wstring();
    search(L"orange", {L"one.txt"});
    Check(Await([&] {
        ContentIndexStatus status;
        return FolderEpoch(db, first) > before_first && config_storage::ReadStatusFile(db, status) &&
            !status.indexing && !status.error && status.indexed_files == 2;
    }, 15000), "a parent search reconciles the changed folder after a same-stamp edit");
    client.Cancel(query.session_id);
    Check(Await([] { return Children().empty(); }) && FolderEpoch(db, second) == before_second,
        "maintenance leaves the clean sibling's scan epoch unchanged through shutdown");
    client.SetContentFolders({});
    Check(Await([&] { return client.GetContentFolders().roots.empty() && !client.GetStatus().indexed_files &&
        Children().empty(); }, 15000), "removing both folder indexes retires the writer");
    client.Stop();
    return failures ? 1 : 0;
}

int RunInstantLifecycleTests(const std::filesystem::path& base) {
    Check(VerifyClosedInstantQueue(), "closed tab loses queued result; other tab keeps its retired worker's terminal update");
    const auto profile = base / L"profile", files = base / L"files";
    std::filesystem::create_directories(profile); std::filesystem::create_directories(files);
    SetEnvironmentVariableW(L"LOCALAPPDATA", profile.c_str());
    SetEnvironmentVariableW(L"PULSE_DOCUMENT_ADMISSION_DIR", profile.c_str());
    const auto logs = base / L"logs";
    SetEnvironmentVariableW(L"PULSE_CONTENT_TIMING_DIR", logs.c_str());
    const auto cache = profile / L"Pulse" / L"ContentIndex" / L"content-v1.sqlite";
    Write(files / L"a.txt", "instant_marker first"); Write(files / L"b.txt", "absent");
    const auto nested = files / L"parent" / L"sub";
    std::filesystem::create_directories(nested);
    for (int i = 0; i < 128; ++i) Write(nested / (L"untouched-" + std::to_wstring(i) + L".txt"), "unchanged");
    struct Host {
        HANDLE process = nullptr;
        ~Host() { if (process) { TerminateProcess(process, 0); WaitForSingleObject(process, 2000); CloseHandle(process); } fixture_host = 0; }
    } host;
    wchar_t shared_mode[8]{};
    const bool shared = GetEnvironmentVariableW(L"PULSE_TEST_INSTANT_SHARED", shared_mode, ARRAYSIZE(shared_mode)) != 0;
    if (shared) {
        const auto token = L"instant-" + std::to_wstring(GetCurrentProcessId());
        SetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", (L"\\\\.\\pipe\\PulseIndex.Test." + token).c_str());
        wchar_t module[32768]{}; GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
        const auto exe = std::filesystem::path(module).parent_path() / L"Pulse.Index.exe";
        std::wstring command = L"\"" + exe.wstring() + L"\" --test-host " + token + L" \"" + files.wstring() + L"\" \"" + (base / L"filename-cache").wstring() + L"\"";
        STARTUPINFOW startup{sizeof(startup)}; PROCESS_INFORMATION process{};
        if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) {
            Check(false, "isolated filename feed host launches"); return 1;
        }
        host.process = process.hProcess; fixture_host = process.dwProcessId; CloseHandle(process.hThread);
        IndexFeedConnection feed(nullptr);
        Check(Await([&] { FileFeedPage page; return feed.Request(true, L"", 0, 0, page) && page.ready; }, 10000), "isolated filename feed is ready");
    }
    ContentSearchClient client;
    client.Start(nullptr, 0, ContentAgentMode::Instant);
    Check(Await([&] { return client.ConfigurationReady(); }), "instant config loads without starting a writer");
    ContentIndexConfig config; config.roots = {{files.wstring()}};
    config.shared_scope = shared;
    client.Configure(config);
    Check(Await([&] { return client.GetConfig().roots.size() == 1; }), "instant scope can be saved without a body database");
    Check(Children().empty() && !std::filesystem::exists(cache), "startup/configuration have no content process or body database");
    if (GetEnvironmentVariableW(L"PULSE_TEST_FOLDER_CACHE", nullptr, 0)) return CheckFolderCache(client, files);
    wchar_t seconds[16]{}; GetEnvironmentVariableW(L"PULSE_TEST_INSTANT_IDLE_SECONDS", seconds, ARRAYSIZE(seconds));
    const DWORD idle_ms = wcstoul(seconds, nullptr, 10) * 1000;
    if (idle_ms) {
        const auto start = GetTickCount64(), cpu = Cpu();
        while (GetTickCount64() - start < idle_ms) { (void)client.GetStatus(); Sleep(100); }
        const double cpu_percent = static_cast<double>(Cpu() - cpu) / (GetTickCount64() - start) / 100.0;
        printf("IDLE wall_ms=%llu cpu_one_core_percent=%.4f\n", GetTickCount64() - start, cpu_percent);
        Check(Children().empty() && !std::filesystem::exists(cache), "over-five-minute idle never starts periodic body reconciliation");
        Check(cpu_percent < 1.0, "instant idle CPU is below one percent of one core");
        client.Stop(); return failures ? 1 : 0;
    }
    ContentSearchRequest request; request.generation = 990001; request.session_id = 1;
    request.root = files.wstring(); request.needle = L"instant_marker"; request.task_scan = true; request.subscribe = true;
    std::map<std::wstring, ContentHit> visible;
    size_t completed = 0, delta_count = 0;
    DWORD last_error = 0;
    auto pump = [&] {
        ContentSearchUpdate update;
        while (client.TakeUpdate(update)) {
            if (update.progress.generation != request.generation) continue;
            if (update.progress.delta) ++delta_count;
            else if (update.progress.done) ++completed;
            if (update.progress.error) last_error = update.progress.error;
            for (auto& hit : update.hits) {
                const auto key = ContentScopeKey(hit.path);
                if (hit.removed) visible.erase(key); else visible[key] = std::move(hit);
            }
        }
    };
    client.SearchAsync(request);
    Check(Await([&] { pump(); return completed == 1 && visible.size() == 1; }), "first-run instant search works without any cache");
    Check(last_error == 0 && !std::filesystem::exists(cache), "successful instant search never writes persistent body cache");
    wchar_t crash_ready[32768]{};
    if (GetEnvironmentVariableW(L"PULSE_TEST_INSTANT_CRASH_READY", crash_ready, ARRAYSIZE(crash_ready))) {
        const auto children = Children();
        { std::ofstream ready(std::filesystem::path(crash_ready), std::ios::trunc); for (auto id : children) ready << id << '\n'; }
        // The isolated harness terminates this parent without running its destructors.
        for (;;) {
            const auto stop_file = std::wstring(crash_ready) + L".stop";
            if (GetFileAttributesW(stop_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
                const auto start = GetTickCount64(); client.Suspend();
                const bool exited = Await([&] { return Children().empty(); }, 2000);
                { std::ofstream result(std::filesystem::path(std::wstring(crash_ready) + L".stopped")); result << (GetTickCount64() - start) << ' ' << exited; }
                client.Stop(); return exited ? 0 : 1;
            }
            Sleep(10);
        }
    }
    Write(files / L"b.txt", "instant_marker newly saved");
    Check(Await([&] { pump(); return visible.size() == 2; }), "changed file is searched and added after initial completion");
    Write(files / L"a.txt", "no longer matches");
    Check(Await([&] { pump(); return visible.size() == 1 && visible.contains(ContentScopeKey((files / L"b.txt").wstring())); }), "modified nonmatch is removed from results");
    std::filesystem::rename(files / L"b.txt", files / L"renamed.txt");
    Check(Await([&] { pump(); return visible.size() == 1 && visible.contains(ContentScopeKey((files / L"renamed.txt").wstring())); }), "rename replaces the old result path");
    std::filesystem::remove(files / L"renamed.txt");
    Check(Await([&] { pump(); return visible.empty(); }), "deleted file is removed by a delta");
    Check(completed == 1 && delta_count >= 4, "changes never restart the full search");
    const auto before_delta = delta_count;
    Write(nested / L"z-trigger.txt", "instant_marker");
    Check(Await([&] { pump(); return visible.size() == 1; }) && delta_count - before_delta <= 3,
        "single nested file change does not scan 128 siblings on parent Modified notification");
    std::filesystem::remove(nested / L"z-trigger.txt");
    Await([&] { pump(); return visible.empty(); });

    Write(files / L"a.txt", "instant_marker again");
    Await([&] { pump(); return visible.size() == 1; });
    ContentSearchClient second;
    second.Start(nullptr, 0, ContentAgentMode::Instant);
    Await([&] { return second.ConfigurationReady(); });
    auto other = request; other.generation = 990010;
    second.SearchAsync(other);
    bool second_done = false;
    Check(Await([&] { ContentSearchUpdate update; while (second.TakeUpdate(update)) second_done |= update.progress.done; return second_done && Children().size() == 2; }), "two independent clients own separate content agents");
    const auto stopped = GetTickCount64(); client.Suspend();
    Check(Await([&] { return Children().size() == 1; }, 2000), "suspend terminates only this client's agent within two seconds");
    printf("SUSPEND elapsed_ms=%llu\n", GetTickCount64() - stopped);
    const auto before = visible.size();
    Write(files / L"after-close.txt", "instant_marker");
    Sleep(250); pump();
    Check(visible.size() == before && client.CurrentGeneration() == 0, "suspended query retains results without restarting");
    second.Stop(); Check(Await([&] { return Children().empty(); }, 2000), "last client's exit leaves no owned content process");

    // Explicit new input resumes; queued old generations must not leak into the result.
    request.generation += 100; client.SearchAsync(request);
    request.generation += 1; client.SearchAsync(request);
    request.generation += 1; client.SearchAsync(request);
    completed = 0; visible.clear(); last_error = 0;
    Check(Await([&] { pump(); return completed == 1 && visible.size() == 2; }), "rapid explicit queries after suspend accept only the latest generation");
    const auto exit = GetTickCount64(); client.Stop();
    printf("STOP elapsed_ms=%llu\n", GetTickCount64() - exit);
    Check(GetTickCount64() - exit < 2000 && Children().empty(), "stop joins the active subscription within two seconds");
    Check(!std::filesystem::exists(cache), "entire lifecycle leaves body cache absent");

    ContentSearchClient interrupted;
    interrupted.Start(nullptr, 0, ContentAgentMode::Instant); Await([&] { return interrupted.ConfigurationReady(); });
    auto interrupted_request = request; interrupted_request.generation += 300;
    interrupted.SearchAsync(interrupted_request);
    bool ready = false, disconnected = false;
    auto interrupted_pump = [&] { ContentSearchUpdate update; while (interrupted.TakeUpdate(update)) {
        ready |= update.progress.done;
        disconnected |= update.progress.subscription_error == ERROR_BROKEN_PIPE &&
            update.progress.subscription_failure == ContentSubscriptionFailure::Transport &&
            update.progress.done && update.progress.delta && !update.progress.live && !update.progress.error;
    } };
    Check(Await([&] { interrupted_pump(); return ready; }), "subscription is ready before simulated agent failure");
    for (const auto id : Children()) { HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, id); if (process) { TerminateProcess(process, 1); CloseHandle(process); } }
    Check(Await([&] { interrupted_pump(); return disconnected; }), "agent failure stops subscription with an explicit error");
    Sleep(400);
    Check(Children().empty(), "agent failure never restarts a full-scope scan automatically");
    interrupted_request.generation += 1; ready = false; interrupted.SearchAsync(interrupted_request);
    Check(Await([&] { interrupted_pump(); return ready; }), "explicit search can restart after agent failure");
    interrupted.Cancel(interrupted_request.session_id);
    Check(Await([&] { return Children().empty(); }, 2000), "cancelling the final task releases its agent within two seconds");
    interrupted.Stop();

    ContentSearchClient scoped;
    scoped.Start(nullptr, 0, ContentAgentMode::Instant); Await([&] { return scoped.ConfigurationReady(); });
    Write(nested / L"scoped.txt", "instant_marker");
    auto scoped_request = request; scoped_request.root = nested.wstring(); scoped_request.generation += 500;
    scoped.SearchAsync(scoped_request); bool scoped_hit = false, scoped_removed = false, scoped_done = false;
    const bool rename_after_complete = GetEnvironmentVariableW(L"PULSE_TEST_INSTANT_RENAME_AFTER_COMPLETE", nullptr, 0) != 0;
    auto scoped_pump = [&] { ContentSearchUpdate update; while (scoped.TakeUpdate(update)) {
        scoped_done |= update.progress.done && !update.progress.delta;
        for (const auto& hit : update.hits) { scoped_hit |= !hit.removed; scoped_removed |= hit.removed; }
    } };
    Check(Await([&] { scoped_pump(); return scoped_hit && (!rename_after_complete || scoped_done); }),
        rename_after_complete ? "scoped query completes within nested requested root" : "scoped query searches within nested requested root");
    std::error_code rename_error;
    std::filesystem::rename(files / L"parent", files / L"renamed-parent", rename_error);
    if (rename_error) printf("ANCESTOR_RENAME error=%d message=%s\n", rename_error.value(), rename_error.message().c_str());
    Check(!rename_error && Await([&] { scoped_pump(); return scoped_removed; }), "renaming an ancestor removes stale descendants from a scoped query");
    scoped.Stop();

    // Unscoped search narrowed to several folders (the user-folder default):
    // root empty, roots set. The wire carries roots.front() in the root field
    // with flag 16; every listed folder is searched, nothing else, and live
    // changes follow the same set.
    ContentSearchClient multi;
    multi.Start(nullptr, 0, ContentAgentMode::Instant); Await([&] { return multi.ConfigurationReady(); });
    const auto multi_a = files / L"multi-a", multi_b = files / L"multi-b", multi_out = files / L"multi-out";
    for (const auto& folder : {multi_a, multi_b, multi_out}) std::filesystem::create_directories(folder);
    Write(multi_a / L"m1.txt", "multi_marker"); Write(multi_b / L"m2.txt", "multi_marker"); Write(multi_out / L"m3.txt", "multi_marker");
    auto multi_request = request;
    multi_request.root.clear(); multi_request.roots = {multi_a.wstring(), multi_b.wstring()};
    multi_request.needle = L"multi_marker"; multi_request.generation += 700; multi_request.subscribe = true;
    multi.SearchAsync(multi_request);
    std::map<std::wstring, bool> multi_hits; bool multi_done = false;
    auto multi_pump = [&] { ContentSearchUpdate update; while (multi.TakeUpdate(update)) {
        if (update.progress.generation != multi_request.generation) continue;
        multi_done |= update.progress.done && !update.progress.delta;
        for (const auto& hit : update.hits) {
            const auto name = std::filesystem::path(hit.path).filename().wstring();
            if (hit.removed) multi_hits.erase(name); else multi_hits[name] = true;
        }
    } };
    Check(Await([&] { multi_pump(); return multi_done; }), "multi-folder query completes");
    Check(multi_hits.count(L"m1.txt") && multi_hits.count(L"m2.txt"), "multi-folder query searches every requested folder");
    Check(!multi_hits.count(L"m3.txt"), "multi-folder query skips folders outside the request");
    Write(multi_b / L"m4.txt", "multi_marker"); Write(multi_out / L"m5.txt", "multi_marker");
    Check(Await([&] { multi_pump(); return multi_hits.count(L"m4.txt") != 0; }), "live change in a requested folder appears");
    Sleep(600); multi_pump();
    Check(!multi_hits.count(L"m5.txt"), "live change outside the requested folders stays out");
    multi.Cancel(multi_request.session_id);
    multi.Stop();

    ContentSearchClient locked;
    locked.Start(nullptr, 0, ContentAgentMode::Instant); Await([&] { return locked.ConfigurationReady(); });
    HANDLE config_mutex = config_storage::NamedMutex(cache.wstring(), L"config");
    WaitForSingleObject(config_mutex, INFINITE);
    locked.Configure(config); Sleep(50);
    const auto lock_stop = GetTickCount64(); locked.Stop();
    Check(GetTickCount64() - lock_stop < 500, "close interrupts contended configuration mutex without waiting for timeout");
    ReleaseMutex(config_mutex); CloseHandle(config_mutex);

    // Build a tiny legacy cache explicitly, then verify read-only compatibility and stale validation.
    { ContentIndex legacy(cache.wstring()); legacy.Configure(config); Check(legacy.WaitUntilIdle(10000), "explicit legacy writer still builds an isolated cache"); }
    const auto before_size = std::filesystem::file_size(cache);
    const auto before_time = std::filesystem::last_write_time(cache);
    Write(files / L"a.txt", "changed to a nonmatch after cache build");
    { ContentIndex instant(cache.wstring(), ContentAgentMode::Instant);
      std::atomic<bool> cancel{false}; size_t hits = 0; bool done = false;
      request.subscribe = false;
      instant.SearchTask(request, cancel, [&](const auto& progress, auto batch) { hits += batch.size(); done |= progress.done; return true; });
      Check(done && hits == 2, "instant scan validates existing cache and rejects stale positive"); }
    Check(std::filesystem::file_size(cache) == before_size && std::filesystem::last_write_time(cache) == before_time,
        "reusing legacy cache does not modify its body database");
    printf("instant lifecycle failures=%d\n", failures);
    return failures ? 1 : 0;
}
