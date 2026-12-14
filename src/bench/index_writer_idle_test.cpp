#include "../index/index_protocol.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <map>
#include <windows.h>
#define private public
#include "../index/index_client.h"
#undef private
#include "../index/index_purge.cpp"
#include "../index/index_client.cpp"
#include "../index/index_feed.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <psapi.h>

namespace {
int failures = 0;
void Check(bool condition, const char* name) {
    std::printf("[%s] %s\n", condition ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!condition) ++failures;
}
uint64_t Time(const FILETIME& time) {
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}
bool CpuTime(HANDLE thread, uint64_t& time) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(thread, &created, &exited, &kernel, &user)) return false;
    time = Time(kernel) + Time(user);
    return true;
}
void CheckIdle(pulse::index::IndexClient& client, const char* name) {
    uint64_t before = 0, after = 0;
    const bool begin = CpuTime(client.writer_.native_handle(), before);
    const auto wall = GetTickCount64();
    Sleep(200);
    const bool end = CpuTime(client.writer_.native_handle(), after);
    const double cpu_ms = static_cast<double>(after - before) / 10000.0;
    std::printf("[BENCH] %s: wall=%llu ms writer CPU=%.3f ms\n", name,
                static_cast<unsigned long long>(GetTickCount64() - wall), cpu_ms);
    // Accommodate coarse Windows thread accounting; the former loop consumes
    // essentially the entire 200 ms interval when a core is available.
    Check(begin && end && after >= before && cpu_ms < 30.0, name);
}
bool ReadPacket(HANDLE pipe, pulse::ipc::MsgHeader& header, std::vector<uint8_t>& payload) {
    const auto deadline = GetTickCount64() + 2000;
    while (GetTickCount64() < deadline) {
        DWORD available = 0, peeked = 0;
        if (!PeekNamedPipe(pipe, &header, sizeof(header), &peeked, &available, nullptr)) return false;
        if (peeked == sizeof(header)) {
            if (header.magic != pulse::index::kIndexMagic || header.payload_size > 2048) return false;
            if (available >= sizeof(header) + header.payload_size) {
                if (!pulse::ipc::PipeRead(pipe, reinterpret_cast<uint8_t*>(&header), sizeof(header))) return false;
                payload.resize(header.payload_size);
                return payload.empty() || pulse::ipc::PipeRead(pipe, payload.data(), header.payload_size);
            }
        }
        Sleep(5);
    }
    return false;
}
}

// Isolated named pipe and real directory watcher. A custom pipe never starts
// the installed service, so the test supplies the host on each cold wake.
int CheckDemand() {
    namespace fs = std::filesystem;
    using namespace pulse::index;
    const auto token = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const auto lab = fs::absolute(fs::path(L"bench_data") / (L"demand-" + token));
    const auto root = lab / L"files", cache = lab / L"index";
    fs::create_directories(root);
    fs::create_directories(cache);
    std::ofstream(root / "before.txt") << "first";
    const auto pipe = LR"(\\.\pipe\PulseIndex.Test.)" + token;
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    const auto exe = fs::path(module).parent_path() / "Pulse.Index.exe";
    auto spawn = [&]() -> HANDLE {
        std::wstring cmd = L"\"" + exe.wstring() + L"\" --test-host " + token +
            L" \"" + root.wstring() + L"\" \"" + cache.wstring() + L"\"";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) return nullptr;
        CloseHandle(pi.hThread);
        return pi.hProcess;
    };
    auto wait = [](auto predicate, DWORD ms) {
        const auto start = GetTickCount64();
        do {
            if (predicate()) return true;
            Sleep(10);
        } while (GetTickCount64() - start < ms);
        return predicate();
    };
    HANDLE host = spawn();
    if (!host) return 2;
    IndexClient client;
    client.Start(nullptr, 0, 0, pipe);
    const auto available = [&] { return WaitNamedPipeW(pipe.c_str(), 5) != FALSE; };
    Check(wait(available, 8000), "isolated host starts");
    Sleep(300);
    Check(!client.Connected(), "application startup leaves the index asleep");
    Query q;
    q.needle = L".txt";
    q.session_id = 61;
    q.subscribe = true;
    auto found = [&](uint32_t id, size_t count, std::wstring_view name) {
        SearchResult result;
        return wait([&] {
            return client.TakeResult(id, result) && result.hits.size() == count &&
                std::any_of(result.hits.begin(), result.hits.end(), [&](const Hit& h) { return h.name == name; });
        }, 12000);
    };
    client.SearchAsync(q, 11);
    Check(found(11, 1, L"before.txt"), "first demand wakes the reader and returns the requested file");
    IndexClient other;
    other.Start(nullptr, 0, 0, pipe);
    other.RefreshVolumesAsync();
    Check(wait([&] { return other.Connected(); }, 3000), "explicit settings refresh can wake a second client");
    Check(wait([&] { return !other.Connected(); }, 8000), "passive settings connection goes to sleep");
    std::ofstream(root / "live.txt") << "second";
    Check(found(11, 2, L"live.txt"), "live subscription still receives changes after another client retires");
    client.CancelSession(q.session_id);
    other.SetLiveUpdates(true);
    Check(wait([&] { return other.Connected(); }, 3000), "explicit change tracking wakes a sleeping client");
    q.subscribe = false;
    client.SearchAsync(q, 12);
    Check(found(12, 2, L"before.txt"), "one-shot search survives a rapid cancellation");
    Check(wait([&] { return !client.Connected(); }, 8000) && other.Connected(),
          "one-shot client sleeps but change collection still holds its lease");
    other.SetLiveUpdates(false);
    SetEnvironmentVariableW(L"PULSE_INDEX_FEED_PIPE", pipe.c_str());
    IndexFeedConnection sizes(nullptr);
    std::vector<IndexedFolderSize> values;
    Check(sizes.FolderSizes({root.wstring()}, values) && values.size() == 1 &&
          sizes.FolderSizes({root.wstring()}, values) && values.size() == 1,
          "folder-size batches reconnect without keeping a passive pipe");
    PROCESS_MEMORY_COUNTERS_EX pm{};
    if (GetProcessMemoryInfo(host, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm)))
        std::printf("[BENCH] isolated host private bytes before idle=%zu\n", static_cast<size_t>(pm.PrivateUsage));
    const auto start = GetTickCount64();
    const bool exited = WaitForSingleObject(host, 26000) == WAIT_OBJECT_0;
    DWORD code = 1;
    Check(exited && GetExitCodeProcess(host, &code) && code == 0, "idle host exits cleanly while the application stays open");
    std::printf("[BENCH] waited %llu ms, exited=%d\n", GetTickCount64() - start, exited);
    CloseHandle(host);
    if (!exited) return 1;
    fs::rename(root / "before.txt", root / "offline.txt");
    fs::remove(root / "live.txt");
    q.subscribe = true;
    client.SearchAsync(q, 13);
    client.CancelSession(q.session_id);
    client.SearchAsync(q, 14);
    host = spawn();
    if (!host) return 2;
    Check(found(14, 1, L"offline.txt"), "reopened snapshot reconciles offline rename and deletion");
    SearchResult stale;
    Check(!client.TakeResult(13, stale), "an offline cancellation cannot deliver stale results");
    client.Stop();
    client.Start(nullptr, 0, 0, pipe);
    Sleep(300);
    Check(!client.Connected(), "restarting a client cannot replay a previous lifetime's subscription");
    client.Stop();
    other.Stop();
    Check(WaitForSingleObject(host, 20000) == WAIT_OBJECT_0, "last client close leaves no host");
    CloseHandle(host);
    return failures ? 1 : 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--demand") return CheckDemand();
    // Run the real writer only. Starting the normal client also launches its
    // connection worker, which would touch the installed service or a helper.
    pulse::index::IndexClient client;
    client.running_ = true;
    client.writer_ = std::thread([&] { client.Writer(); });
    CheckIdle(client, "disconnected volume refresh sleeps instead of spinning");
    {
        std::lock_guard lock(client.mu_);
        Check(client.volume_refresh_requested_, "offline volume refresh remains pending");
        client.volume_refresh_requested_ = false;
    }
    pulse::index::Query query;
    query.session_id = 741;
    query.needle = L"isolated-writer-test";
    query.path_prefix = L"C:\\isolated-writer-fixture";
    client.SearchAsync(query, 91);
    CheckIdle(client, "disconnected search sleeps instead of spinning");
    {
        std::lock_guard lock(client.mu_);
        const auto found = client.pending_searches_.find(query.session_id);
        Check(client.have_pending_ && found != client.pending_searches_.end() && found->second.first == 91 &&
              found->second.second.needle == query.needle, "offline search retains request and payload");
    }
    client.CancelSession(query.session_id);
    CheckIdle(client, "disconnected cancellation sleeps instead of spinning");
    {
        std::lock_guard lock(client.mu_);
        Check(!client.have_pending_ && client.pending_searches_.empty() &&
              client.cancelled_sessions_.size() == 1 && client.cancelled_sessions_[0] == query.session_id,
              "offline cancellation removes search and retains cancellation");
    }
    query.session_id = 742;
    client.SearchAsync(query, 92);
    client.RefreshVolumesAsync();

    HANDLE read_pipe = INVALID_HANDLE_VALUE, write_pipe = INVALID_HANDLE_VALUE;
    const bool created = CreatePipe(&read_pipe, &write_pipe, nullptr, 4096) != FALSE;
    Check(created, "create isolated in-process transport without index service");
    if (created) {
        { std::lock_guard lock(client.pipe_mu_); client.pipe_ = write_pipe; }
        client.connected_ = true;
        client.pending_cv_.notify_all();
        bool volume = false, search = false, cancel = false, framing = true;
        for (unsigned i = 0; i < 3; ++i) {
            pulse::ipc::MsgHeader header{};
            std::vector<uint8_t> payload;
            if (!ReadPacket(read_pipe, header, payload)) { framing = false; break; }
            pulse::ipc::PayloadReader reader(payload.data(), payload.size());
            if (header.type == pulse::index::REQ_IDX_VOLUMES)
                volume = header.request_id == 0 && payload.empty();
            else if (header.type == pulse::index::REQ_IDX_SEARCH) {
                uint32_t flags = 0, sort = 0, limit = 0, offset = 0;
                uint64_t session = 0;
                std::wstring needle, prefix;
                search = header.request_id == 92 && reader.GetU32(flags) && reader.GetU32(sort) &&
                    reader.GetU32(limit) && reader.GetU32(offset) && reader.GetString(needle) &&
                    reader.GetString(prefix) && reader.GetU64(session) && needle == query.needle &&
                    prefix == query.path_prefix && session == query.session_id;
            } else if (header.type == 8) {
                uint64_t session = 0;
                cancel = reader.GetU64(session) && session == 741;
            } else framing = false;
        }
        Check(framing && volume, "reconnection sends retained REQ_IDX_VOLUMES");
        Check(framing && search, "reconnection sends retained search with exact request and payload");
        Check(framing && cancel, "reconnection sends retained session cancellation");
        // Let the writer finish bookkeeping after its last successful write.
        const auto drained_deadline = GetTickCount64() + 1000;
        bool drained = false;
        do {
            { std::lock_guard lock(client.mu_);
              drained = !client.have_pending_ && client.pending_searches_.empty() &&
                        !client.volume_refresh_requested_ && client.cancelled_sessions_.empty(); }
            if (!drained) Sleep(1);
        } while (!drained && GetTickCount64() < drained_deadline);
        Check(drained, "successfully sent pending work is drained");
    }
    client.connected_ = false;
    client.running_ = false;
    client.pending_cv_.notify_all();
    const bool stopped = WaitForSingleObject(client.writer_.native_handle(), 1000) == WAIT_OBJECT_0;
    Check(stopped, "shutdown wakes disconnected writer and exits within one second");
    if (!stopped) {
        // Terminate only this isolated test; avoid an unbounded destructor join.
        TerminateProcess(GetCurrentProcess(), 124);
        return 124;
    }
    client.Stop();
    if (read_pipe != INVALID_HANDLE_VALUE) CloseHandle(read_pipe);
    std::printf("[SUMMARY] %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
