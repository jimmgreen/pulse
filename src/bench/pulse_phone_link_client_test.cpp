#include "../app/phone_link_client.h"
#include "../common/command_line.h"
#include "../common/json_value.h"
#include "../ipc/elevated_transfer_transport.h"

#include <windows.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <future>
#include <string_view>

namespace {
using namespace pulse;
using namespace pulse::phone_link;
using elevated::Handle;
using namespace std::chrono_literals;

constexpr uint16_t kFixturePort = 39549;
constexpr std::wstring_view kFixtureStateName = L"合成 状态";
int failures = 0;

void Check(bool passed, const char* test) {
    std::printf("[%s] %s\n", passed ? "PASS" : "FAIL", test);
    if (!passed) ++failures;
}

std::wstring Image() {
    std::wstring image(32768, L'\0');
    const auto size = GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size()));
    image.resize(size < image.size() ? size : 0);
    return image;
}

bool Transfer(HANDLE handle, char* bytes, DWORD size, bool write) {
    while (size) {
        DWORD transferred = 0;
        const BOOL ok = write ? WriteFile(handle, bytes, size, &transferred, nullptr) :
                                ReadFile(handle, bytes, size, &transferred, nullptr);
        if (!ok || !transferred) return false;
        bytes += transferred;
        size -= transferred;
    }
    return true;
}

std::string ReadFrame(HANDLE handle) {
    uint32_t size = 0;
    if (!Transfer(handle, reinterpret_cast<char*>(&size), sizeof(size), false) ||
        !size || size > 512 * 1024) return {};
    std::string frame(size, '\0');
    return Transfer(handle, frame.data(), size, false) ? frame : std::string{};
}

bool ReplyFrame(HANDLE handle, std::string frame) {
    auto size = static_cast<uint32_t>(frame.size());
    return Transfer(handle, reinterpret_cast<char*>(&size), sizeof(size), true) &&
           Transfer(handle, frame.data(), size, true);
}

bool IdentificationOnly(HANDLE pipe) {
    if (!ImpersonateNamedPipeClient(pipe)) return false;
    Handle token;
    HANDLE raw_token = nullptr;
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw_token)) token.Reset(raw_token);
    SECURITY_IMPERSONATION_LEVEL level{};
    DWORD size = 0;
    const bool identification = token && GetTokenInformation(token.Get(), TokenImpersonationLevel,
        &level, sizeof(level), &size) && level == SecurityIdentification;
    RevertToSelf();
    return identification;
}

int Serve(const std::wstring& name, bool args_valid) {
    Handle pipe(CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, nullptr));
    if (!pipe) return 2;
    for (;;) {
        if (!ConnectNamedPipe(pipe.Get(), nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) return 3;
        json::Value request;
        const auto frame = ReadFrame(pipe.Get());
        const auto* version = json::Parse(frame, request) ? request.find("version") : nullptr;
        const auto* id = request.find("id");
        const auto* command = request.find("command");
        if (!version || version->as_number() != 1 || !id || id->as_number() == 0 ||
            !command || !command->is_object()) {
            DisconnectNamedPipe(pipe.Get());
            continue;
        }
        const auto action = command->get_string("action");
        if (action == "silent") {
            const auto signal_name = json::Wide(command->get_string("signal"));
            Handle signal(OpenEventW(EVENT_MODIFY_STATE, FALSE, signal_name.c_str()));
            if (signal) SetEvent(signal.Get());
            char next = 0;
            Transfer(pipe.Get(), &next, 1, false);
            DisconnectNamedPipe(pipe.Get());
            continue;
        }
        if (action == "oversize") {
            uint32_t oversized = 512 * 1024 + 1;
            Transfer(pipe.Get(), reinterpret_cast<char*>(&oversized), sizeof(oversized), true);
        } else if (action == "duplicate") {
            ReplyFrame(pipe.Get(), "{\"version\":1,\"version\":1,\"id\":1,\"ok\":true,\"data\":{}}");
        } else {
            auto response = json::Value::Object();
            response.set("version", 1);
            response.set("id", id->as_number() + (action == "mismatch" ? 1 : 0));
            response.set("ok", action != "failure");
            if (action == "failure") {
                response.set("error", "合成错误");
            } else {
                auto data = json::Value::Object();
                data.set("args_valid", args_valid);
                data.set("identify_only", IdentificationOnly(pipe.Get()));
                data.set("echo", command->get_string("text"));
                data.set("pid", static_cast<uint64_t>(GetCurrentProcessId()));
                data.set("pipe", json::Utf8(name));
                response.set("data", std::move(data));
            }
            ReplyFrame(pipe.Get(), json::Serialize(response));
        }
        FlushFileBuffers(pipe.Get());
        DisconnectNamedPipe(pipe.Get());
        if (action == "shutdown") return 0;
    }
}

std::future<Reply> Request(Client& client, std::string command) {
    auto promise = std::make_shared<std::promise<Reply>>();
    auto result = promise->get_future();
    if (!client.Request(std::move(command), [promise](Reply reply) {
            promise->set_value(std::move(reply));
        })) {
        promise->set_value({false, {}, L"not_queued"});
    }
    return result;
}

Reply Await(std::future<Reply> result) {
    if (result.wait_for(12s) != std::future_status::ready) return {false, {}, L"test_timeout"};
    return result.get();
}

json::Value Data(const Reply& reply) {
    json::Value data;
    if (reply.ok) json::Parse(reply.data_json, data);
    return data;
}

DWORD Pid(const json::Value& data) {
    const auto* pid = data.find("pid");
    return pid ? static_cast<DWORD>(pid->as_number()) : 0;
}

int UnitTests() {
    const auto temporary = std::filesystem::temp_directory_path() /
        (L"Pulse.PhoneLink.Fixture-" + std::to_wstring(GetCurrentProcessId()) +
         L"-" + std::to_wstring(GetTickCount64()));
    const auto state = temporary / kFixtureStateName;
    Client client;
    Options options{Image(), state.wstring() + L"\\", L"192.168.2.3", kFixturePort, true, true};
    Check(!client.Start({}) && client.Start(options), "accept only configured startup");
    Check(!client.AllowHelperForeground(), "never grant foreground before verifying the helper");
    auto result = Await(Request(client, R"({"action":"echo","text":"谱架 \n消息"})"));
    const auto data = Data(result);
    const DWORD pid = Pid(data);
    Handle helper(pid ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid) : nullptr);
    Check(result.ok && data.get_bool("args_valid") && data.get_string("echo") == "谱架 \n消息" &&
          pid != 0, "fixed launch and Unicode arguments, UTF-8 command, framed correlated reply");
    Check(data.get_bool("identify_only"), "pipe server can identify the client without impersonating it");
    if (!helper) return 1;

    result = Await(Request(client, R"({"action":"failure"})"));
    Check(!result.ok && result.error == L"合成错误", "surface server error from a correlated reply");
    for (const char* action : {"mismatch", "oversize", "duplicate"}) {
        result = Await(Request(client, "{\"action\":\"" + std::string(action) + "\"}"));
        Check(!result.ok && result.error == L"protocol_error", action);
    }
    result = Await(Request(client, R"({"action":"echo"},"injected":true)"));
    Check(!result.ok && result.error == L"invalid_command", "reject a malformed inner command before sending");
    Check(!client.Request(std::string(512 * 1024 + 1, 'x'), [](Reply) {}),
          "reject requests exceeding the frame cap");

    const auto before_timeout = GetTickCount64();
    result = Await(Request(client, R"({"action":"silent"})"));
    Check(!result.ok && result.error == L"request_timed_out" &&
          GetTickCount64() - before_timeout < 8000, "silent verified pipe reaches a bounded read deadline");

    const auto signal_name = L"Local\\Pulse.PhoneLink.Test." + std::to_wstring(GetCurrentProcessId());
    Handle active(CreateEventW(nullptr, TRUE, FALSE, signal_name.c_str()));
    auto command_json = json::Value::Object();
    command_json.set("action", "silent");
    command_json.set("signal", json::Utf8(signal_name));
    auto pending = Request(client, json::Serialize(command_json));
    const bool reading = active && WaitForSingleObject(active.Get(), 2000) == WAIT_OBJECT_0;
    std::array<std::future<Reply>, 32> queued;
    for (auto& request : queued) request = Request(client, R"({"action":"echo"})");
    Check(reading && !client.Request(R"({"action":"echo"})", [](Reply) {}), "bound the waiting request queue");
    const auto before_stop = GetTickCount64();
    client.Stop(false);
    result = Await(std::move(pending));
    Check(reading && !result.ok && result.error == L"cancelled" && GetTickCount64() - before_stop < 1000,
          "release in-flight I/O and finish its callback during stop");
    bool cancelled_all = true;
    for (auto& request : queued) {
        const auto queued_reply = Await(std::move(request));
        if (queued_reply.error != L"cancelled") cancelled_all = false;
    }
    Check(cancelled_all, "complete every queued callback with cancellation");

    Client reopened;
    Client stale;
    options.state_dir = (temporary / L"." / kFixtureStateName).wstring();
    Check(reopened.Start(options), "reopen from the normalized state directory");
    result = Await(Request(reopened, R"({"action":"echo"})"));
    Check(result.ok && Pid(Data(result)) == pid, "reuse the verified same-state helper");
    Check(stale.Start(options) && Pid(Data(Await(Request(stale, R"({"action":"echo"})")))) == pid,
          "bind stale client to the first verified helper");
    reopened.Stop(true);
    Check(WaitForSingleObject(helper.Get(), 2000) == WAIT_OBJECT_0, "shut down the verified helper");
    if (WaitForSingleObject(helper.Get(), 0) == WAIT_TIMEOUT) TerminateProcess(helper.Get(), 3);

    const bool restart = reopened.Start(options);
    const DWORD replacement_pid = restart ? Pid(Data(Await(Request(reopened, R"({"action":"echo"})")))) : 0;
    Handle replacement(replacement_pid ? OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, replacement_pid) : nullptr);
    stale.Stop(true);
    result = Await(Request(reopened, R"({"action":"echo"})"));
    Check(replacement && replacement_pid != pid && Pid(Data(result)) == replacement_pid,
          "a stale stop cannot target the replacement helper at the same endpoint");
    reopened.Stop(true);
    if (replacement && WaitForSingleObject(replacement.Get(), 2000) == WAIT_TIMEOUT) {
        TerminateProcess(replacement.Get(), 3);
        WaitForSingleObject(replacement.Get(), 2000);
    }

    const auto pipe = json::Wide(data.get_string("pipe"));
    std::error_code error;
    std::filesystem::create_directory(temporary, error);
    const auto other_image = temporary / L"其他 监听器.exe";
    const bool copied = CopyFileW(options.helper_path.c_str(), other_image.c_str(), TRUE) != FALSE;
    std::wstring command = QuoteWindowsArgument(other_image.wstring()) + L" --fixture " + QuoteWindowsArgument(pipe);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION info{};
    const bool started = copied && CreateProcessW(other_image.c_str(), command.data(), nullptr, nullptr,
        FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info);
    Handle wrong_process(info.hProcess), wrong_thread(info.hThread);
    const auto ready_deadline = GetTickCount64() + 2000;
    bool listening = false;
    while (started && !listening && GetTickCount64() < ready_deadline) {
        listening = WaitNamedPipeW(pipe.c_str(), 20) != FALSE;
        if (!listening) Sleep(20);
    }
    if (listening && client.Start(options)) result = Await(Request(client, R"({"action":"echo"})"));
    else result = {};
    client.Stop(true);
    Check(listening && !result.ok && result.error == L"peer_rejected" &&
          WaitForSingleObject(wrong_process.Get(), 0) == WAIT_TIMEOUT,
          "reject a different image on the same pipe and leave it running during stop");
    if (wrong_process) {
        TerminateProcess(wrong_process.Get(), 3);
        WaitForSingleObject(wrong_process.Get(), 2000);
    }
    std::filesystem::remove(other_image, error);
    std::filesystem::remove(temporary, error);
    return failures ? 1 : 0;
}

int Bridge(const wchar_t* helper, const wchar_t* state, const wchar_t* port_text,
           const wchar_t* address = nullptr, bool clipboard_at_start = false) {
    wchar_t* end = nullptr;
    const auto port = std::wcstoul(port_text, &end, 10);
    if (end == port_text || *end || port == 0 || port > UINT16_MAX) return 2;
    Client client;
    Options options{helper, state, address ? address : L"127.0.0.1", static_cast<uint16_t>(port),
                    true, false, address != nullptr};
    options.clipboard_at_start = clipboard_at_start;
    Check(client.Start(options), "start isolated LumiLink client");
    auto snapshot = Await(Request(client, R"({"action":"snapshot"})"));
    auto snapshot_data = Data(snapshot);
    const auto ready_deadline = GetTickCount64() + 2500;
    while (snapshot.ok && !snapshot_data.get_bool("serverReady") && GetTickCount64() < ready_deadline) {
        Sleep(25);
        snapshot = Await(Request(client, R"({"action":"snapshot"})"));
        snapshot_data = Data(snapshot);
    }
    Check(snapshot.ok && snapshot_data.get_bool("serverReady"),
          "read a live snapshot after the isolated Rust listener becomes ready");
    const auto* clipboard = snapshot_data.find("clipboard");
    Check(clipboard && clipboard->get_bool("on", !clipboard_at_start) == clipboard_at_start,
          "apply the configured clipboard state at helper startup");
    if (!snapshot.ok) std::fwprintf(stderr, L"snapshot: %ls\n", snapshot.error.c_str());
    const auto pairing = Await(Request(client, R"({"action":"open_pairing"})"));
    const auto pairing_data = Data(pairing);
    const auto* pair = pairing_data.find("pair");
    const auto expected_host = "&host=" + json::Utf8(options.bind) + "&port=" + std::to_string(port);
    Check(pairing.ok && pair && pair->get_string("uri").find(expected_host) != std::string::npos,
          "pairing URI advertises the selected test listener");
    const auto closed = Await(Request(client, R"({"action":"close_pairing"})"));
    Check(closed.ok, "close isolated pairing");
    client.Stop(false);
    Check(client.Start(options) && Await(Request(client, R"({"action":"watch"})")).ok,
          "resume state observation using the existing Rust helper");
    client.Stop(true);
    return failures ? 1 : 0;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wstring_view(argv[1]) == L"--fixture") return Serve(argv[2], false);
    if (argc >= 5 && std::wstring_view(argv[1]) == L"--bridge") {
        const bool clipboard_at_start = argc == 6 && std::wstring_view(argv[5]) == L"--clipboard";
        if (argc != 5 && !clipboard_at_start) return 2;
        return Bridge(argv[2], argv[3], argv[4], nullptr, clipboard_at_start);
    }
    if (argc == 6 && std::wstring_view(argv[1]) == L"--bridge-lan") return Bridge(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 1) return UnitTests();
    if (std::wstring_view(argv[1]) != L"--pulse-host") return 2;

    std::wstring pipe, client, state, bind, port;
    bool isolated = false, existing = false;
    for (int i = 2; i < argc; ++i) {
        const std::wstring_view flag(argv[i]);
        if (flag == L"--pulse-test") isolated = true;
        else if (flag == L"--pulse-existing-state") existing = true;
        else if (i + 1 == argc) return 2;
        else if (flag == L"--pulse-pipe") pipe = argv[++i];
        else if (flag == L"--pulse-client") client = argv[++i];
        else if (flag == L"--state") state = argv[++i];
        else if (flag == L"--bind") bind = argv[++i];
        else if (flag == L"--port") port = argv[++i];
        else return 2;
    }
    const auto normalized = std::filesystem::path(state).lexically_normal();
    const auto state_name = normalized.has_filename() ? normalized.filename() : normalized.parent_path().filename();
    const bool arguments = pipe.starts_with(LR"(\\.\pipe\Pulse.LumiLink.)") &&
        CompareStringOrdinal(client.c_str(), -1, Image().c_str(), -1, TRUE) == CSTR_EQUAL &&
        state_name == kFixtureStateName && bind == L"127.0.0.1" &&
        isolated && existing && port == std::to_wstring(kFixturePort);
    return pipe.empty() ? 2 : Serve(pipe, arguments);
}
