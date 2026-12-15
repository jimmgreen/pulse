// The default fixture redirects every UNC to a private local directory.
// --loopback allows just that fixture via the local administrative share.
#include <windows.h>
#include <winnetwk.h>
#include <shlobj.h>
#include "../index/network_agent_client.h"
#include "../index/network_index.h"
#include "../index/index_config.h"
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
namespace fs = std::filesystem;
const std::wstring share = LR"(\\fixture.invalid\team)";
const std::wstring child = share + L"\\private";
const std::wstring extended = LR"(\\?\UNC\fixture.invalid\team)";
fs::path fixture;
std::wstring allowed_loopback;
std::atomic<bool> unexpected_path = false;
std::atomic<DWORD> root_error = ERROR_SUCCESS, child_error = ERROR_SUCCESS;
DWORD metadata_error = ERROR_SUCCESS;
int metadata_calls = 0, provider_calls = 0;
bool reparse = false;
std::atomic<bool> fail_next_watch = false;
std::atomic<DWORD> reconnect_wait = 0;
const std::wstring wsl_root = LR"(\\wsl$\Fixture\home\dev)";
const std::wstring wsl_case = LR"(\\wsl$\Fixture\home\Dev)";
const std::wstring web_root = LR"(\\host.invalid@SSL\DavWWWRoot\Projects)";
const std::wstring web_plain = LR"(\\host.invalid\DavWWWRoot\Projects)";
const std::wstring cloud_root = LR"(X:\)";
std::atomic<int> mounted_scans{}, mounted_opens{}, cloud_device{1};

std::wstring MountedLocal(std::wstring_view path) {
    const std::pair<std::wstring_view, const wchar_t*> mounts[] = {
        {LR"(\\?\UNC\wsl$\Fixture\home\dev)", L"dev"},
        {LR"(\\?\UNC\wsl$\Fixture\home\Dev)", L"case"},
        {LR"(\\?\UNC\host.invalid@SSL\DavWWWRoot\Projects)", L"web"},
        {LR"(\\?\UNC\host.invalid\DavWWWRoot\Projects)", L"plain"},
        {LR"(\\?\X:)", L"cloud"},
    };
    for (const auto& [prefix, name] : mounts) {
        if (!path.starts_with(prefix) || (path.size() > prefix.size() && path[prefix.size()] != L'\\')) continue;
        if (path.find(L"..") != path.npos || path.find(L"online-only\\") != path.npos) {
            unexpected_path = true;
            return {};
        }
        return (fixture / name).wstring() + std::wstring(path.substr(prefix.size()));
    }
    return {};
}

ULONGLONG WINAPI FixtureTicks() {
    return GetTickCount64() + reconnect_wait.load();
}

DWORD WINAPI WaitForFixture(DWORD count, const HANDLE* events, BOOL all, DWORD timeout) {
    if (timeout != INFINITE && !reconnect_wait.load()) {
        reconnect_wait = timeout;
        return WAIT_TIMEOUT;
    }
    return WaitForMultipleObjects(count, events, all, timeout);
}

std::wstring LocalPath(std::wstring_view path) {
    if (!allowed_loopback.empty() && path.starts_with(allowed_loopback) &&
        (path.size() == allowed_loopback.size() || path[allowed_loopback.size()] == L'\\') &&
        path.find(L"..") == path.npos)
        return std::wstring(path);
    if (path.starts_with(extended) && (path.size() == extended.size() || path[extended.size()] == L'\\') &&
        path.find(L"..") == path.npos) {
        return (fixture / "files").wstring() + std::wstring(path.substr(extended.size()));
    }
    if (!path.starts_with(L"\\\\") && path.starts_with(fixture.wstring())) return std::wstring(path);
    unexpected_path = true;
    return {};
}

HANDLE WINAPI OpenFixture(LPCWSTR path, DWORD access, DWORD sharing, LPSECURITY_ATTRIBUTES security,
                          DWORD disposition, DWORD attributes, HANDLE source) {
    if (const auto local = MountedLocal(path); !local.empty()) {
        ++mounted_opens;
        if (access != FILE_READ_ATTRIBUTES || !(attributes & FILE_FLAG_OPEN_NO_RECALL) ||
            !(attributes & FILE_FLAG_OPEN_REPARSE_POINT)) unexpected_path = true;
        return CreateFileW(local.c_str(), access, sharing, security, disposition, attributes, source);
    }
    if (path == extended && fail_next_watch.exchange(false)) {
        SetLastError(ERROR_BAD_NETPATH);
        return INVALID_HANDLE_VALUE;
    }
    return CreateFileW(LocalPath(path).c_str(), access, sharing, security, disposition, attributes, source);
}

void TagPlaceholder(WIN32_FIND_DATAW& entry) {
    if (std::wstring_view(entry.cFileName) == L"online-only" ||
        std::wstring_view(entry.cFileName) == L"cloud.txt") entry.dwFileAttributes |= FILE_ATTRIBUTE_OFFLINE;
}

BOOL WINAPI NextFixture(HANDLE handle, LPWIN32_FIND_DATAW data) {
    if (!FindNextFileW(handle, data)) return FALSE;
    TagPlaceholder(*data);
    return TRUE;
}

HANDLE WINAPI FindFixture(LPCWSTR path, FINDEX_INFO_LEVELS level, LPVOID data, FINDEX_SEARCH_OPS search,
                          LPVOID filter, DWORD flags) {
    auto local = MountedLocal(path);
    if (local.empty()) local = LocalPath(path);
    else ++mounted_scans;
    const auto failure = std::wstring_view(path).starts_with(extended + L"\\private\\")
        ? child_error.load() : root_error.load();
    if (failure) { SetLastError(failure); return INVALID_HANDLE_VALUE; }
    const auto result = FindFirstFileExW(local.c_str(), level, data, search, filter, flags);
    if (result != INVALID_HANDLE_VALUE) TagPlaceholder(*static_cast<WIN32_FIND_DATAW*>(data));
    return result;
}

BOOL WINAPI Attributes(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID data) {
    ++metadata_calls;
    if (metadata_error) { SetLastError(metadata_error); return FALSE; }
    if (!GetFileAttributesExW(LocalPath(path).c_str(), level, data)) return FALSE;
    if (reparse) static_cast<WIN32_FILE_ATTRIBUTE_DATA*>(data)->dwFileAttributes |= FILE_ATTRIBUTE_REPARSE_POINT;
    return TRUE;
}

DWORD WINAPI MapDrive(LPCWSTR device, LPWSTR out, DWORD capacity) {
    std::wstring_view mapping;
    if (std::wstring_view(device) == L"Z:")
        mapping = LR"(\Device\Mup\;LanmanRedirector\;Z:42\fixture.invalid\team\private)";
    else if (std::wstring_view(device) == L"Y:")
        mapping = LR"(\Device\WebDavRedirector\;Y:55\host.invalid@SSL\DavWWWRoot\Projects)";
    else if (std::wstring_view(device) == L"X:" && cloud_device)
        mapping = cloud_device == 1 ? LR"(\Device\Volume{fixture-a})" : LR"(\Device\Volume{fixture-b})";
    if (mapping.empty() || capacity < mapping.size() + 2) return 0;
    std::copy(mapping.begin(), mapping.end(), out);
    out[mapping.size()] = out[mapping.size() + 1] = 0;
    return static_cast<DWORD>(mapping.size() + 2);
}

DWORD WINAPI OfflineProvider(LPCWSTR, DWORD, LPVOID, LPDWORD) {
    ++provider_calls;
    return ERROR_CONNECTION_UNAVAIL;
}
} // namespace

namespace pulse::index {
std::wstring TestCacheRoot() { return fixture.wstring(); }
}

#define UserIndexRoot TestCacheRoot
#define QueryDosDeviceW MapDrive
#define WNetGetUniversalNameW OfflineProvider
#define CreateFileW OpenFixture
#define FindFirstFileExW FindFixture
#define FindNextFileW NextFixture
#define GetFileAttributesExW Attributes
#define GetTickCount64 FixtureTicks
#define WaitForMultipleObjects WaitForFixture
#include "../index/network_index.cpp"
#undef WaitForMultipleObjects
#undef GetTickCount64
#undef GetFileAttributesExW
#undef FindNextFileW
#undef FindFirstFileExW
#undef CreateFileW
#undef WNetGetUniversalNameW
#undef QueryDosDeviceW
#undef UserIndexRoot

namespace {
HRESULT WINAPI FixtureAppData(HWND, int, HANDLE, DWORD, LPWSTR out) {
    return wcscpy_s(out, MAX_PATH, fixture.c_str()) == 0 ? S_OK : E_FAIL;
}
}
namespace pulse::index::agent {
std::wstring MountedFixturePipe() {
    return LR"(\\.\pipe\PulseMountedFixture-)" + std::to_wstring(GetCurrentProcessId());
}
}
#define PipeName MountedFixturePipe
#define QueryDosDeviceW MapDrive
#define SHGetFolderPathW FixtureAppData
#include "../index/network_agent_client.cpp"
#undef SHGetFolderPathW
#undef QueryDosDeviceW
#undef PipeName

namespace pulse::index {
struct NetworkAgentClientTestAccess {
    static bool FirstSnapshot(const std::wstring& config) {
        if (NetworkAgentClient::ConfigMayHaveRoots(config)) return false;
        NetworkAgentClient client;
        client.pipe_name_ = agent::MountedFixturePipe();
        if (client.MayHaveRoots()) return false;
        client.agent_process_ = OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId());
        if (!client.agent_process_) return false;
        client.running_ = true;
        const auto pipe = CreateNamedPipeW(client.pipe_name_.c_str(), PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096, 4096, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) return false;
        std::atomic<bool> done = false;
        std::thread peer([&] {
            for (const auto expected : {agent::REQ_ADD_ROOT, agent::REQ_ROOTS}) {
                if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) break;
                uint32_t type = 0, id = 0;
                std::vector<uint8_t> payload;
                if (!ReadFrame(pipe, type, id, payload) || type != expected) break;
                ipc::PayloadWriter reply;
                reply.PutU32(1);
                if (type == agent::REQ_ADD_ROOT) {
                    ipc::PayloadReader reader(payload.data(), payload.size());
                    std::wstring selected;
                    if (!reader.GetString(selected) || selected != wsl_root) break;
                    reply.PutString({});
                } else {
                    reply.PutString(wsl_root);
                    reply.PutU32(1);
                    reply.PutU32(100);
                    reply.PutU32(1);
                    reply.PutU32(0);
                    reply.PutString({});
                    reply.PutString({});
                }
                const auto header = agent::MakeHeader(type == agent::REQ_ADD_ROOT ? agent::RSP_RESULT :
                    agent::RSP_ROOTS, id, static_cast<uint32_t>(reply.data().size()));
                if (!ipc::PipeWrite(pipe, reinterpret_cast<const uint8_t*>(&header), sizeof(header)) ||
                    !ipc::PipeWrite(pipe, reply.data().data(), static_cast<DWORD>(reply.data().size()))) break;
                FlushFileBuffers(pipe);
                DisconnectNamedPipe(pipe);
            }
            done = true;
        });
        const bool added = client.AddRoot(wsl_root);
        for (int i = 0; i < 30 && !done; ++i) {
            CancelSynchronousIo(peer.native_handle());
            Sleep(5);
        }
        peer.join();
        CloseHandle(pipe);
        const auto roots = client.Roots();
        return added && roots.size() == 1 && roots[0].path == wsl_root && client.MayHaveRoots();
    }
};

struct NetworkIndexTestAccess {
    static bool RemapBeforeTake(NetworkIndex& index) {
        Query query;
        query.path_prefix = cloud_root;
        query.needle = L".txt";
        query.limit = 5;
        constexpr uint32_t id = 70001;
        index.SearchAsync(query, id);
        const auto end = GetTickCount64() + 4000;
        bool available = false;
        while (GetTickCount64() < end) {
            {
                std::lock_guard lock(index.mu_);
                if (index.result_id_ == id) {
                    available = index.result_.total == 1;
                    break;
                }
            }
            Sleep(5);
        }
        cloud_device = 2;
        SearchResult result;
        return available && index.TakeResult(id, result) && !result.total && result.hits.empty();
    }
    static bool NoAutomaticScans(NetworkIndex& index) {
        std::lock_guard lock(index.mu_);
        std::vector<std::wstring> due;
        const auto future = std::chrono::steady_clock::now() + std::chrono::hours(24 * 30);
        const auto next = index.CollectDueRootsLocked(future, due);
        return next == std::chrono::steady_clock::time_point::max() && due.empty() &&
            std::all_of(index.roots_.begin(), index.roots_.end(), [](const auto& root) {
                return root.mount_ticket && !root.info.watching && !root.info.building &&
                    (!root.shard || !root.shard->mapping) && !root.overlay;
            });
    }
    static void Add(NetworkIndex& index, const std::wstring& path) {
        index.running_ = true;
        {
            std::lock_guard lock(index.mu_);
            NetworkIndex::RootState root;
            root.info.path = path;
            index.roots_.push_back(std::move(root));
        }
        Build(index, path);
        if (!index.search_thread_.joinable())
            index.search_thread_ = std::thread([&] { index.SearchLoop(); });
    }
    static void Build(NetworkIndex& index, const std::wstring& path = share) {
        index.BuildRoot(path, index.generation_);
    }
    static bool WarmStart(NetworkIndex& index) {
        auto& root = index.roots_.front();
        root.last_crawl_end = {};
        const auto now = crawl_schedule::Clock::now();
        root.startup_due = crawl_schedule::StartupDue(now, std::chrono::seconds(2));
        index.SetWatching(share, true);
        std::vector<std::wstring> due;
        const auto next = index.CollectDueRootsLocked(now, due);
        return due.empty() && next == root.startup_due && next > now && root.info.online;
    }
    static void Watch(NetworkIndex& index, bool connected) {
        index.SetWatching(share, connected, connected ? ERROR_SUCCESS : ERROR_NETNAME_DELETED);
    }
    static bool Pending(NetworkIndex& index) {
        std::lock_guard lock(index.mu_);
        return index.dirty_roots_.contains(share);
    }
    static void StartWatch(NetworkIndex& index) {
        index.watch_wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        index.watch_thread_ = std::thread([&] { index.WatchLoop(); });
    }
    static std::shared_ptr<const void> Snapshot(NetworkIndex& index, bool ready) {
        std::lock_guard lock(index.mu_);
        if (index.roots_.size() != 1) return {};
        auto& root = index.roots_.front();
        if (ready && (!root.info.online || !root.info.watching || root.info.building ||
            !root.overlay || root.last_crawl_end < root.overlay->watch_started ||
            root.last_crawl_failed || index.dirty_roots_.contains(root.info.path))) return {};
        return root.shard;
    }
    static bool Retry(NetworkIndex& index) {
        auto& root = index.roots_.front();
        const auto now = crawl_schedule::Clock::now();
        std::vector<std::wstring> due;
        const auto next = index.CollectDueRootsLocked(now, due);
        if (!due.empty() || next != root.overlay->retry_due || root.overlay->retries.size() != 1 ||
            next <= now || next > now + crawl_schedule::kMetadataRetry) return false;
        root.overlay->retry_due = now;
        index.RetryMetadata();
        return root.overlay->retries.empty() && !root.change_pending;
    }
    static bool NoScan(NetworkIndex& index) {
        return index.roots_.front().overlay->pending_scans.empty();
    }
    static void Notify(NetworkIndex& index, const std::wstring& name, DWORD action = FILE_ACTION_MODIFIED) {
        const auto length = static_cast<DWORD>(name.size() * sizeof(wchar_t));
        const auto bytes = static_cast<DWORD>(offsetof(FILE_NOTIFY_INFORMATION, FileName)) + length;
        std::vector<DWORD> buffer((bytes + 3) / 4);
        auto* info = reinterpret_cast<FILE_NOTIFY_INFORMATION*>(buffer.data());
        info->Action = action;
        info->FileNameLength = length;
        memcpy(info->FileName, name.data(), length);
        index.ObserveChanges(share, reinterpret_cast<BYTE*>(buffer.data()), bytes);
    }
};
} // namespace pulse::index

namespace {
template<class Condition>
bool WaitUntil(Condition condition, DWORD timeout = 4000) {
    const auto end = GetTickCount64() + timeout;
    do {
        if (condition()) return true;
        Sleep(5);
    } while (GetTickCount64() < end);
    return false;
}

bool Search(pulse::index::NetworkIndex& index, size_t count, uint64_t public_size = 0,
            const std::wstring& scope = {}, std::wstring_view name = L"public.txt") {
    using namespace pulse::index;
    static uint32_t id = 0;
    Query query;
    query.needle = L".txt";
    query.path_prefix = scope;
    query.limit = 25;
    SearchResult result;
    index.SearchAsync(query, ++id);
    if (!WaitUntil([&] { return index.TakeResult(id, result); }) ||
        result.total != count || result.hits.size() != count || result.error) return false;
    return !public_size || std::any_of(result.hits.begin(), result.hits.end(), [&](const Hit& hit) {
        return hit.name == name && hit.size == public_size;
    });
}

int RunMounted() {
    using namespace pulse::index;
    using Access = NetworkIndexTestAccess;
    fixture = fs::current_path() / (L"mounted-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                    std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(fixture)) return 2;
    for (const auto sub : {"dev", "case", "web", "plain", "cloud", "files"}) {
        fs::create_directory(fixture / sub);
        std::ofstream(fixture / sub / (std::string(sub) + ".txt")) << "one";
    }
    fs::create_directory(fixture / "cloud/online-only");
    std::ofstream(fixture / "cloud/online-only/never-read.txt") << "placeholder";
    int failed = 0;
    const auto check = [&](bool ok, const char* name) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
        failed += !ok;
    };
    const auto config = NetworkConfigPath();
    const auto legacy = std::vector<std::wstring>{wsl_root, LR"(\\wsl$\Fixture)", web_root, web_plain, cloud_root};
    if (!SaveNetworkRootsFile(config, legacy)) return 2;
    const auto raw_timestamp = fs::last_write_time(config);
    check(NetworkAgentClientTestAccess::FirstSnapshot(config),
          "the first manual addition refreshes client roots even with no persistent SMB configuration");
    {
        NetworkIndex index;
        index.Start(nullptr, 0, 0);
        const auto ready = [&](const std::wstring& path) {
            return WaitUntil([&] { return NetworkRootsCover(index.Roots(), path, true); });
        };
        check(index.Roots().empty() && Access::NoAutomaticScans(index) && !mounted_opens && !mounted_scans,
              "legacy WSL, WebDAV and cloud paths do not wake providers at startup");
        check(!index.AddRoot(LR"(\\wsl$\Fixture)") && !index.AddRoot(LR"(\\wsl$\Fixture\..\etc)") &&
              !index.AddRoot(LR"(\\.\pipe\fake)") && !mounted_opens,
              "distribution root, traversal and device paths remain refused");
        check(index.AddRoot(wsl_root) && ready(wsl_root) && index.AddRoot(wsl_case) && ready(wsl_case) &&
              Search(index, 1, 3, wsl_root, L"dev.txt") && Search(index, 1, 3, wsl_case, L"case.txt"),
              "two case-distinct WSL directories retain separate names and retrieval scopes");
        check(index.AddRoot(L"Y:\\") && ready(web_root) && Search(index, 1, 3, L"Y:\\", L"web.txt") &&
              index.AddRoot(web_plain) && ready(web_plain) && Search(index, 1, 3, web_plain, L"plain.txt"),
              "mapped WebDAV and plain DavWWWRoot are both user-initiated snapshots");
        check(index.AddRoot(cloud_root) && ready(cloud_root) && Search(index, 1, 3, cloud_root, L"cloud.txt") &&
              !unexpected_path && mounted_opens == 5 && mounted_scans == 5,
              "one root metadata handle per selection, no file reads or descent into online-only children");
        check(Access::NoAutomaticScans(index) && fs::last_write_time(config) == raw_timestamp &&
              !fs::exists(ShardPath(cloud_root, 0)) && !fs::exists(ShardPath(wsl_root, 0)) &&
              !fs::exists(ShardPath(web_root, 0)), "session snapshots have no watch, future deadlines or disk shards");
        check(index.ChangeCoverage(cloud_root) == ChangeState::NotCovered &&
              index.ChangeCoverage(wsl_root) == ChangeState::NotCovered &&
              index.ChangeCoverage(web_plain) == ChangeState::NotCovered &&
              !provider_calls && mounted_scans == 5 && mounted_opens == 5,
              "background change summaries do not contact a mount or its network provider");
        std::ofstream(fixture / "dev/dev.txt") << "changed";
        check(Search(index, 1, 3, wsl_root, L"dev.txt") && mounted_scans == 5,
              "queries use the snapshot without a provider probe or implicit refresh");
        index.Rebuild(wsl_root);
        check(ready(wsl_root) && Search(index, 1, 7, wsl_root, L"dev.txt") && mounted_scans == 6,
              "a targeted manual rebuild reads only the selected root");
        root_error = ERROR_ACCESS_DENIED;
        index.Rebuild(wsl_case);
        check(WaitUntil([&] {
            const auto roots = index.Roots();
            return std::any_of(roots.begin(), roots.end(), [](const auto& info) {
                return info.path == wsl_case && !info.online && !info.error.empty() && !info.building;
            });
        }) && Access::NoAutomaticScans(index) && Search(index, 0, 0, wsl_case),
              "failed manual refresh hides old rows and never schedules a background retry");
        root_error = ERROR_SUCCESS;
        check(Access::RemapBeforeTake(index),
              "a remap between search completion and result delivery invalidates the queued page");
        check(!NetworkRootsCover(index.Roots(), cloud_root, true) && Search(index, 0, 0, cloud_root),
              "a different device under the same drive letter cannot read the previous snapshot");
        index.Rebuild();
        check(ready(wsl_case) && ready(web_root) && ready(web_plain) && ready(wsl_root) &&
              !NetworkRootsCover(index.Roots(), cloud_root, true) && Access::NoAutomaticScans(index),
              "manual rebuild all refreshes current selections without approving a replacement drive");
        std::ofstream(fixture / "cloud/cloud.txt") << "new-data";
        check(index.AddRoot(cloud_root) && ready(cloud_root) && Search(index, 1, 8, cloud_root, L"cloud.txt"),
              "explicit selection of a remapped drive creates a fresh snapshot");
        LiveNetworkMatches live;
        std::mutex live_lock;
        LiveNetworkWalk(cloud_root, L".txt", false, live, live_lock, {}, {});
        check(live.complete && !live.error && live.total == 1 && !unexpected_path,
              "live name search also avoids opening cloud placeholders");
        cloud_device = 0;
        check(index.RemoveRoot(cloud_root) && index.RemoveRoot(wsl_case) &&
              Search(index, 0, 0, wsl_case) && Search(index, 1, 7, wsl_root, L"dev.txt"),
              "detached drives and case-distinct roots can be removed independently");
        std::vector<std::wstring> saved;
        check(LoadNetworkRootsFile(config, saved) && saved.empty(),
              "a detached legacy mount does not invalidate unrelated SMB settings");
        check(index.AddRoot(share) && ready(share) && LoadNetworkRootsFile(config, saved) &&
              saved == std::vector<std::wstring>{share},
              "adding an SMB root does not write private snapshots to the configuration");
        check(index.RemoveRoot(share) && LoadNetworkRootsFile(config, saved) && saved.empty() &&
              Search(index, 1, 7, wsl_root, L"dev.txt") && Access::NoAutomaticScans(index),
              "removing the last SMB root preserves explicitly selected snapshots");
        const auto nested = wsl_root + L"\\inner";
        fs::create_directory(fixture / "dev/inner");
        std::ofstream(fixture / "dev/inner/old.txt") << "old";
        index.Rebuild(wsl_root);
        check(ready(wsl_root) && Search(index, 2, 7, wsl_root, L"dev.txt") &&
              index.AddRoot(nested) && WaitUntil([&] {
                  const auto roots = index.Roots();
                  return std::any_of(roots.begin(), roots.end(), [&](const auto& info) {
                      return info.path == nested && info.online && !info.building;
                  });
              }), "overlapping mounted snapshots are both populated before access changes");
        root_error = ERROR_ACCESS_DENIED;
        index.Rebuild(nested);
        check(WaitUntil([&] {
            const auto roots = index.Roots();
            return std::any_of(roots.begin(), roots.end(), [&](const auto& info) {
                return info.path == nested && !info.online && !info.error.empty() && !info.building;
            });
        }) && Search(index, 0, 0, nested) && Access::NoAutomaticScans(index),
              "a newly denied subtree cannot fall back to stale names from a parent snapshot");
        root_error = ERROR_SUCCESS;
    }
    {
        const int before = mounted_opens + mounted_scans;
        NetworkIndex index;
        index.Start(nullptr, 0, 0);
        check(index.Roots().empty() && Search(index, 0) && mounted_opens + mounted_scans == before &&
              !unexpected_path, "an agent restart forgets selections without touching the real providers");
    }
    if (fixture.parent_path() == fs::current_path() && fixture.filename().wstring().starts_with(L"mounted-") &&
        fs::symlink_status(fixture).type() == fs::file_type::directory)
        fs::remove_all(fixture);
    check(!fs::exists(fixture), "private mount fixtures and cache removed");
    return failed ? 1 : 0;
}

int RunLoopback() {
    using namespace pulse::index;
    using Access = NetworkIndexTestAccess;
    const auto cwd = fs::canonical(fs::current_path());
    const auto root = fs::canonical(fs::path(__FILE__).parent_path().parent_path().parent_path() / "bench_data");
    if (!cwd.wstring().starts_with(root.wstring() + L"\\") || cwd.root_name() != L"D:") return 2;
    fixture = cwd / (L"share-live-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                     std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(fixture)) return 2;
    const auto files = fixture / L"files";
    const auto paused = fixture / L"paused";
    const auto staged = fixture / L"incoming";
    fs::create_directory(files);
    fs::create_directory(staged);
    std::ofstream(files / L"public.txt") << "one";
    std::ofstream(staged / L"second.txt") << "two";
    const auto unc = LR"(\\localhost\D$)" + files.wstring().substr(2);
    allowed_loopback = LR"(\\?\UNC\)" + unc.substr(2);
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << label << std::endl;
        failures += !ok;
    };
    if (!SaveNetworkRootsFile(NetworkConfigPath(), {unc})) return 2;
    {
        NetworkIndex index;
        index.Start(nullptr, 0, 0);
        check(WaitUntil([&] { return Access::Snapshot(index, true) && Search(index, 1, 3, unc); }, 15000),
              "SMB loopback enumerates a real UNC directory and arms the recursive watch");
        const auto original = Access::Snapshot(index, true);
        fs::rename(files / L"public.txt", files / L"renamed.txt");
        check(WaitUntil([&] { return Search(index, 1, 3, unc, L"renamed.txt"); }) &&
              original && original == Access::Snapshot(index, true),
              "real SMB rename updates query results without replacing the baseline shard");
        fs::rename(staged, files / L"tree");
        check(WaitUntil([&] { return Search(index, 2, 3, unc + L"\\", L"second.txt"); }) &&
              original && original == Access::Snapshot(index, true),
              "real SMB move-in indexes a pre-populated subtree incrementally");
        index.Rebuild(unc);
        check(WaitUntil([&] {
            const auto current = Access::Snapshot(index, true);
            return current && current != original && Search(index, 2, 3, unc, L"renamed.txt");
        }, 15000), "verified SMB snapshot persists before the interruption");
    }
    // Withdraw just the test directory, never the share, redirector or network.
    fs::rename(files, paused);
    {
        NetworkIndex index;
        index.Start(nullptr, 0, 0);
        index.Rebuild(unc);
        check(WaitUntil([&] {
            const auto roots = index.Roots();
            return roots.size() == 1 && !roots[0].online && !roots[0].building &&
                !roots[0].error.empty() && roots[0].indexed_items == 3;
        }, 15000) && Access::Snapshot(index, false) && Search(index, 0, 0, unc),
              "temporarily missing SMB folder retains the complete on-disk index across restart");
        fs::rename(paused / L"renamed.txt", paused / L"restored.txt");
        fs::rename(paused, files);
        index.Rebuild(unc);
        check(WaitUntil([&] {
            return Access::Snapshot(index, true) && Search(index, 2, 3, unc, L"restored.txt");
        }, 15000), "restored SMB folder revalidates files changed while unavailable and resumes watching");
    }
    check(!unexpected_path, "all SMB accesses stayed in the single temporary loopback scope");
    if (fixture.parent_path() == cwd && fixture.filename().wstring().starts_with(L"share-live-") &&
        fs::symlink_status(fixture).type() == fs::file_type::directory)
        fs::remove_all(fixture);
    check(!fs::exists(fixture), "real SMB fixture and test cache cleaned up");
    return failures ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--mounts") return RunMounted();
    if (argc == 2 && std::string_view(argv[1]) == "--loopback") return RunLoopback();
    using namespace pulse::index;
    using Access = NetworkIndexTestAccess;
    int failed = 0;
    const auto check = [&](bool ok, const char* name) {
        std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << std::endl;
        failed += !ok;
    };
    check(NormalizeNetworkRoot(L"  \"//fixture.invalid/team/private/\"  ") == child &&
          NormalizeNetworkRoot(LR"(\\?\uNc\fixture.invalid\team\private\)") == child &&
          NormalizeNetworkRoot(LR"(\\192.0.2.5\研发 资料\2026)") == LR"(\\192.0.2.5\研发 资料\2026)",
          "canonical UNC, mixed-case extended UNC and Unicode folders");
    check(network_share::ResolveSharePath(L"Z:\\") == child &&
          network_share::ResolveSharePath(L"Z:/docs/photos/") == child + L"\\docs\\photos" &&
          provider_calls == 0, "local mapping preserves the nested share on drive root and descendants");
    for (const auto path : {LR"(\\server)", LR"(\\?\C:\folder)", LR"(\\.\pipe\name)",
                            LR"(\\?\GLOBALROOT\Device\HarddiskVolume1)", LR"(\\wsl$\Ubuntu)",
                            LR"(\\?\UnC\WSL.localhost\Ubuntu)", LR"(\\server\share\..)",
                            LR"(\\server\share\.\dir)", LR"(\\server\share\\docs)", LR"(\\server\share\*)",
                            LR"(\\server\IPC$)", LR"(\\server\Pipe\fake)", LR"(\\server\mailslot\test)",
                            LR"(Z:\..\private)", LR"(Z:docs)", LR"(\\server@SSL\DavWWWRoot)"}) {
        check(NormalizeNetworkRoot(path).empty() && network_share::ResolveSharePath(path).empty(),
              "invalid or non-SMB path rejected before provider lookup");
    }
    check(!provider_calls && NormalizeNetworkRoot(L"Z:\\") == child &&
          NormalizeNetworkRoot(L"Z:\\docs") == child + L"\\docs" && provider_calls == 2,
          "disconnected provider falls back to an explicit local SMB mapping");
    check(crawl_schedule::StatusPollInterval(false, true) < crawl_schedule::StatusPollInterval(false, false) &&
          crawl_schedule::StatusPollInterval(false, false) < crawl_schedule::StatusPollInterval(true, false),
          "status polling slows when idle and again when there are no shares");

    fixture = fs::current_path() / (L"share-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                    std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(fixture)) return 2;
    const auto files = fixture / "files";
    fs::create_directories(files / "private");
    std::ofstream(files / "public.txt") << "one";
    std::ofstream(files / "private/secret.txt") << "secret";
    {
        NetworkIndex index;
        Access::Add(index, share);
        check(Access::WarmStart(index) && Search(index, 2, 3), "fresh cached startup keeps its reconcile deadline");
        check(Search(index, 1, 0, extended + L"\\private\\"), "extended scope finds ordinary UNC shard rows");
        index.Rebuild(LR"(\\.\pipe\bad)");
        check(!Access::Pending(index), "a malformed rebuild target cannot broaden to every share");
        std::ofstream(files / "public.txt") << "changed";
        Access::Notify(index, L"public.txt");
        check(Search(index, 2, 7) && !Access::Pending(index), "watch updates file size without rebuilding");
        metadata_error = ERROR_NETWORK_UNREACHABLE;
        Access::Notify(index, L"public.txt");
        metadata_error = ERROR_SUCCESS;
        check(Search(index, 2, 7), "temporary metadata failure does not fabricate a deletion");
        std::ofstream(files / "public.txt") << "new";
        const int retries = metadata_calls;
        check(Access::Retry(index) && metadata_calls == retries + 1 && Search(index, 2, 3),
              "one delayed attribute retry repairs the row without a full scan");
        std::ofstream(files / "public.txt") << "changed";
        Access::Notify(index, L"public.txt");
        const int before = metadata_calls;
        Access::Notify(index, L"..\\outside");
        check(metadata_calls == before, "out-of-scope watch notification never probes a sibling");
        reparse = true;
        Access::Notify(index, L"private", FILE_ACTION_ADDED);
        reparse = false;
        check(Access::NoScan(index), "a newly linked directory cannot launch a recursive scan");

        Access::Watch(index, false);
        root_error = ERROR_BAD_NETPATH;
        Access::Build(index);
        const auto offline = index.Roots().front();
        check(!offline.online && !offline.error.empty() && offline.indexed_items == 3 && Search(index, 0),
              "disconnected share retains the full snapshot without promising online results");
        root_error = ERROR_SUCCESS;
        Access::Watch(index, true);
        check(Access::Pending(index) && Search(index, 2, 7), "reconnect reuses cached rows and queues reconciliation");
        Access::Build(index);
        Access::Add(index, child);
        child_error = ERROR_ACCESS_DENIED;
        Access::Build(index, child);
        check(Search(index, 1, 7) && fs::exists(RecheckPath(share)) && fs::exists(RecheckPath(child)),
              "denied nested root also masks its cached entries in the parent");
        check(SaveNetworkRootsFile(NetworkConfigPath(), {share, child}),
              "restart configuration written under the test cache only");
    }
    {
        NetworkIndex index;
        index.Start(nullptr, 0, 0);
        check(WaitUntil([&] {
            const auto roots = index.Roots();
            return roots.size() == 2 && !roots[0].error.empty() && !roots[1].error.empty();
        }) && Search(index, 0), "restart cannot revive previously denied cache rows before verification");
        child_error = ERROR_SUCCESS;
        index.Rebuild();
        check(WaitUntil([&] {
            const auto roots = index.Roots();
            return roots.size() == 2 && roots[0].progress == 100 && roots[1].progress == 100;
        }) && Search(index, 2, 7) && !fs::exists(RecheckPath(share)) && !fs::exists(RecheckPath(child)),
              "verified complete reindex restores access and clears recheck markers");
        index.Stop();
    }
    {
        NetworkIndex index;
        Access::Add(index, share);
        fail_next_watch = true;
        Access::StartWatch(index);
        check(WaitUntil([&] { return index.Roots().front().watching; }) &&
              reconnect_wait > 0 && reconnect_wait <= 60000 && Access::Pending(index) && Search(index, 2, 7),
              "watch worker reconnects on its own timer and serves cache before the next crawl");
    }
    check(!unexpected_path, "every filesystem request stayed inside the isolated fixture");
    if (fixture.parent_path() == fs::current_path() && fixture.filename().wstring().starts_with(L"share-") &&
        fs::symlink_status(fixture).type() == fs::file_type::directory)
        fs::remove_all(fixture);
    check(!fs::exists(fixture), "test cache cleaned up");
    return failed ? 1 : 0;
}
