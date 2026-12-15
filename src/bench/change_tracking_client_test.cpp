// Standalone transport regression executable; includes the implementation to test
// the wire decoder and bounded exchange without exposing test-only public APIs.
#include "../index/change_tracking_client.cpp"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <psapi.h>

namespace {
// A private pipe, private history, and no service/network discovery. The
// simulated journal flag exercises the sleep handshake, not NTFS replay.
int CheckIdle(bool journal, bool mixed = false, bool close_parked = false) {
    using namespace pulse::index;
    namespace fs = std::filesystem;
    const auto token = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    const auto lab = fs::absolute(fs::path("bench_data") / (L"tracking-" + token));
    const auto root = lab / L"files", cache = lab / L"index";
    fs::create_directories(root);
    fs::create_directories(cache);
    std::ofstream(root / "initial.txt") << "first";
    std::ofstream(root / "remove.txt") << "delete";
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    const auto exe = fs::path(module).parent_path() / "Pulse.Index.exe";
    const auto pipe = LR"(\\.\pipe\PulseIndex.Test.)" + token;
    SetEnvironmentVariableW(L"PULSE_INDEX_TEST_JOURNAL", mixed ? L"2" : journal ? L"1" : nullptr);
    std::atomic<HANDLE> host{};
    std::atomic<unsigned> starts{};
    auto wake = [&] {
        if (host && WaitForSingleObject(host, 0) == WAIT_TIMEOUT) return;
        std::wstring cmd = L"\"" + exe.wstring() + L"\" --test-host " + token +
            L" \"" + root.wstring() + L"\" \"" + cache.wstring() + L"\"";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) return;
        CloseHandle(pi.hThread);
        if (auto previous = host.exchange(pi.hProcess)) CloseHandle(previous);
        ++starts;
    };
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        std::fflush(stdout);
        if (!ok) ++failures;
    };
    ChangeTrackingClient client;
    client.Start(nullptr, 0, wake, pipe, root.wstring());
    client.SetEnabled(true);
    uint32_t id = 0;
    auto query = [&](bool require_event) {
        const auto deadline = GetTickCount64() + 7000;
        do {
            ChangeResponse result;
            client.QueryDetailsAsync(root.wstring(), 0, 0, 200, ++id);
            while (!client.TakeDetails(id, result) && GetTickCount64() < deadline) Sleep(10);
            if ((result.state == ChangeState::Available || result.state == ChangeState::Gap) &&
                (!require_event || std::any_of(result.records.begin(), result.records.end(),
                    [](const auto& event) { return event.path.ends_with(L"observed.txt"); }))) return true;
            Sleep(100);
        } while (GetTickCount64() < deadline);
        return false;
    };
    check(query(false) && starts == 1, "first observation wakes the isolated index once");
    if (!host) return 2;
    std::ofstream(root / "observed.txt") << "change";
    check(query(true), "real folder notification is visible before idle");
    const auto idle = GetTickCount64();
    const bool exited = WaitForSingleObject(host, 22000) == WAIT_OBJECT_0;
    PROCESS_MEMORY_COUNTERS_EX mem{sizeof(mem)};
    if (!exited) GetProcessMemoryInfo(host, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem));
    std::printf("[BENCH] idle_ms=%llu exited=%d private_commit=%zu working_set=%zu\n",
        GetTickCount64() - idle, exited, mem.PrivateUsage, mem.WorkingSetSize);
    check(exited == journal, journal ? "only acknowledged tracking remains: host exits" :
                                      "directory notification backend stays live");
    if (mixed && exited) {
        std::ofstream(root / "offline.txt") << "offline";
        fs::rename(root / "initial.txt", root / "renamed.txt");
        fs::remove(root / "remove.txt");
    }
    if (exited) Sleep(11000);
    check(starts == 1, "lease renewal alone never restarts a sleeping host");
    if (close_parked) {
        client.Stop();
        check(starts == 2, "closing while parked wakes once to save outstanding events");
        client.Start(nullptr, 0, wake, pipe, root.wstring());
        client.SetEnabled(true);
    }
    const auto wake_tick = GetTickCount64();
    check(query(true) && starts == (journal ? 2u : 1u), "history survives idle and the first real query succeeds");
    std::printf("[BENCH] first_details_ms=%llu starts=%u\n", GetTickCount64() - wake_tick, starts.load());
    if (mixed) {
        ChangeResponse result;
        client.QueryDetailsAsync(root.wstring(), 0, 0, 200, ++id);
        const auto until = GetTickCount64() + 5000;
        while (!client.TakeDetails(id, result) && GetTickCount64() < until) Sleep(10);
        auto count = [&](const wchar_t* name, ChangeKind kind) {
            return std::count_if(result.records.begin(), result.records.end(), [&](const auto& event) {
                return event.path.ends_with(name) && event.kind == kind;
            });
        };
        check(count(L"offline.txt", ChangeKind::Created) == 1, "create during standby is delivered once");
        check(count(L"renamed.txt", ChangeKind::Renamed) == 1 &&
              std::any_of(result.records.begin(), result.records.end(), [](const auto& event) {
                  return event.path.ends_with(L"renamed.txt") && event.old_path.ends_with(L"initial.txt");
              }), "standby rename keeps both paths");
        check(count(L"remove.txt", ChangeKind::Deleted) == 1, "delete during standby reaches the owner");
    }
    client.SetEnabled(false);
    client.Stop();
    check(WaitForSingleObject(host, 23000) == WAIT_OBJECT_0, "last observer released: host exits");
    CloseHandle(host);
    if (!failures) fs::remove_all(lab);
    return failures ? 1 : 0;
}
}

int main(int argc, char** argv) {
    using namespace pulse;
    using namespace pulse::index;
    if (argc == 2 && std::string_view(argv[1]) == "--idle") return CheckIdle(true);
    if (argc == 2 && std::string_view(argv[1]) == "--mixed") return CheckIdle(true, true);
    if (argc == 2 && std::string_view(argv[1]) == "--close-parked") return CheckIdle(true, true, true);
    if (argc == 2 && std::string_view(argv[1]) == "--watch") return CheckIdle(false);
    if (argc > 1) {
        HANDLE pipe = INVALID_HANDLE_VALUE;
        bool leased = false;
        const auto started = GetTickCount64();
        ULONGLONG renew = 0;
        std::vector<uint8_t> response;
        auto exchange = [&](uint32_t type, const std::vector<uint8_t>& payload) {
            ExchangeDiagnostics diagnostic;
            const bool ok = Exchange(pipe, type, payload, response, kIndexMagic, &diagnostic, 10000);
            std::printf("t=%llu type=%u ok=%d stage=%s error=%lu elapsed=%llu skipped=%u\n",
                GetTickCount64() - started, type, ok, diagnostic.stage, diagnostic.error, diagnostic.elapsed, diagnostic.skipped);
            std::fflush(stdout); return ok;
        };
        while (GetTickCount64() - started < 35000) {
            if (pipe == INVALID_HANDLE_VALUE) {
                pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                if (pipe == INVALID_HANDLE_VALUE) {
                    std::printf("connect error=%lu\n", GetLastError()); std::fflush(stdout);
                    std::this_thread::sleep_for(std::chrono::seconds(1)); continue;
                }
                ULONG pid = 0; GetNamedPipeServerProcessId(pipe, &pid);
                std::printf("production pipe server pid=%lu\n", pid);
                exchange(REQ_IDX_STATUS, {});
            }
            if (!leased || GetTickCount64() >= renew) {
                ipc::PayloadWriter lease; lease.PutU32(1);
                leased = exchange(REQ_IDX_CHANGE_LEASE, lease.data()); renew = GetTickCount64() + 10000;
            }
            ipc::PayloadWriter request; request.PutU64(0); request.PutU32(6);
            for (const auto* path : {L"C:\\", L"C:\\Users", L"C:\\Users\\Public", L"C:\\Users\\Public\\Desktop", L"C:\\Users\\Public\\Documents", L"C:\\Program Files"}) request.PutString(path);
            if (leased && exchange(REQ_IDX_CHANGE_SUMMARIES, request.data())) {
                ChangeResponse decoded; const bool ok = Decode(response, false, decoded);
                std::printf("decode=%d global=%u rows=%zu", ok, static_cast<uint32_t>(decoded.state), decoded.summaries.size());
                for (const auto& row : decoded.summaries) std::printf(" state=%u/count=%u", static_cast<uint32_t>(row.state),row.count);
                std::printf("\n"); std::fflush(stdout);
            } else { CloseHandle(pipe); pipe = INVALID_HANDLE_VALUE; leased = false; }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (pipe != INVALID_HANDLE_VALUE) {
            if (leased) { ipc::PayloadWriter lease; lease.PutU32(0); exchange(REQ_IDX_CHANGE_LEASE, lease.data()); }
            CloseHandle(pipe);
        }
        return 0;
    }
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };
    check(IsNetworkPath(L"\\\\server\\share\\dir") && IsNetworkPath(L"\\\\?\\UNC\\server\\share\\dir") &&
          !IsNetworkPath(L"C:\\dir") && !IsNetworkPath(L"\\\\?\\C:\\dir"), "local and UNC endpoint routing");
    check(IsNetworkPath(L"\\\\?\\unc\\server\\share\\dir") &&
          IsNetworkPath(L"\\\\?\\UnC\\server\\share\\dir"), "canonical lowercase UNC endpoint routing");
    ipc::PayloadWriter summary;
    summary.PutU32(1); summary.PutU32(1); summary.PutString(L"C:\\folder");
    summary.PutU64(123); summary.PutU32(3); summary.PutU32(1);
    for (uint32_t i = 0; i < 6; ++i) summary.PutU32(i);
    summary.PutU32(2); summary.PutU32(1); summary.PutU32(1);
    ChangeResponse result;
    check(Decode(summary.data(), false, result) && result.summaries.size() == 1 &&
          result.summaries[0].initial_count == 2 && result.summaries[0].has_deleted &&
          result.summaries[0].counts[5] == 5, "summary fields and baseline count");
    auto truncated = summary.data(); truncated.pop_back(); result = {};
    check(!Decode(truncated, false, result), "truncated summary rejected");
    ipc::PayloadWriter details;
    details.PutU32(0); details.PutU64(42); details.PutU32(1);
    details.PutU64(43); details.PutU64(123); details.PutU32(5); details.PutU32(1);
    details.PutU32(1); details.PutString(L"C:\\new"); details.PutString(L"C:\\old");
    result = {};
    check(Decode(details.data(), true, result) && result.next_cursor == 42 &&
          result.records.size() == 1 && result.records[0].kind == ChangeKind::MovedOut &&
          result.records[0].source == ChangeSource::InitialMtime, "detail cursor and source");
    wchar_t name[128]{};
    swprintf_s(name, L"\\\\.\\pipe\\PulseTrackingTest-%lu", GetCurrentProcessId());
    HANDLE server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE, 1, 4096, 4096, 0, nullptr);
    HANDLE client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (server != INVALID_HANDLE_VALUE && client != INVALID_HANDLE_VALUE) {
        const auto start = GetTickCount64();
        std::vector<uint8_t> response;
        const bool ok = Exchange(client, REQ_IDX_CHANGE_LEASE, {}, response);
        const auto elapsed = GetTickCount64() - start;
        check(!ok && elapsed < 3500, "old host silent response times out");
    } else check(false, "create isolated test pipe");
    if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
    if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE, 1, 65536, 65536, 0, nullptr);
    client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (server != INVALID_HANDLE_VALUE && client != INVALID_HANDLE_VALUE) {
        bool server_ok = true;
        uint32_t ids[2]{};
        std::thread host([&] {
            for (int turn = 0; turn < 2 && server_ok; ++turn) {
                ipc::MsgHeader request{};
                server_ok = Transfer(server, &request, sizeof(request), false);
                ids[turn] = request.request_id;
                for (int i = 0; i < 20 && server_ok; ++i) {
                    auto broadcast = MakeIndexHdr(RSP_IDX_STATUS, 0, 0);
                    server_ok = Transfer(server, &broadcast, sizeof(broadcast), true);
                }
                // A late same-type reply must not satisfy a newer request.
                auto stale = MakeIndexHdr(RSP_IDX_CHANGE_LEASE, request.request_id - 1, 1);
                uint8_t marker = 99;
                server_ok = server_ok && Transfer(server, &stale, sizeof(stale), true) &&
                    Transfer(server, &marker, 1, true);
                auto valid = MakeIndexHdr(RSP_IDX_CHANGE_LEASE, request.request_id, 1);
                marker = static_cast<uint8_t>(turn + 1);
                server_ok = server_ok && Transfer(server, &valid, sizeof(valid), true) &&
                    Transfer(server, &marker, 1, true);
            }
        });
        std::vector<uint8_t> response;
        const bool first = Exchange(client, REQ_IDX_CHANGE_LEASE, {}, response) && response == std::vector<uint8_t>{1};
        const bool second = Exchange(client, REQ_IDX_CHANGE_LEASE, {}, response) && response == std::vector<uint8_t>{2};
        host.join();
        check(first && second && server_ok, "status backlog and stale reply cannot cause false unavailability");
        check(ids[0] != 0 && ids[1] != 0 && ids[0] != ids[1], "wire requests have unique nonzero identifiers");
        CloseHandle(server); server = INVALID_HANDLE_VALUE;
        check(!Exchange(client, REQ_IDX_CHANGE_LEASE, {}, response), "disconnected host remains unavailable");
    } else check(false, "create isolated status backlog pipe");
    if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
    if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    server = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE, 1, 65536, 65536, 0, nullptr);
    client = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (server != INVALID_HANDLE_VALUE && client != INVALID_HANDLE_VALUE) {
        bool served = false;
        std::thread host([&] {
            ipc::MsgHeader request{};
            if (!Transfer(server, &request, sizeof(request), false)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(1800));
            auto response = MakeIndexHdr(RSP_IDX_CHANGE_SUMMARIES, request.request_id, 0);
            served = Transfer(server, &response, sizeof(response), true);
        });
        std::vector<uint8_t> response;
        ExchangeDiagnostics diagnostic;
        const bool ok = Exchange(client, REQ_IDX_CHANGE_SUMMARIES, {}, response, kIndexMagic, &diagnostic, 10000);
        host.join();
        check(ok && served && diagnostic.elapsed >= 1700, "slow valid summary does not falsely disconnect");
        HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread cancellation([&] { std::this_thread::sleep_for(std::chrono::milliseconds(100)); SetEvent(cancel); });
        diagnostic = {};
        const bool cancelled = !Exchange(client, REQ_IDX_CHANGE_SUMMARIES, {}, response, kIndexMagic, &diagnostic, 10000, cancel);
        cancellation.join();
        check(cancelled && diagnostic.error == ERROR_OPERATION_ABORTED && diagnostic.elapsed < 1000,
              "stop interrupts silent long data request promptly");
        CloseHandle(cancel);
    } else check(false, "create isolated slow-summary pipe");
    if (client != INVALID_HANDLE_VALUE) CloseHandle(client);
    if (server != INVALID_HANDLE_VALUE) CloseHandle(server);
    return failures ? 1 : 0;
}
