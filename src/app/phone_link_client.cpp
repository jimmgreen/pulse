#include "phone_link_client.h"

#ifdef PULSE_WITH_PHONE_LINK

#include "../common/command_line.h"
#include "../common/current_user_security.h"
#include "../common/json_value.h"
#include "../common/path_utils.h"
#include "../ipc/elevated_transfer_transport.h"

#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pulse::phone_link {
namespace {
using elevated::Handle;

constexpr DWORD kMaxFrame = 512 * 1024;
constexpr size_t kMaxQueuedRequests = 32;
constexpr DWORD kConnectTimeoutMs = 4500;
constexpr DWORD kExchangeTimeoutMs = 6500; // Covers the helper's four-second UI and two-second reply deadlines.
constexpr DWORD kShutdownTimeoutMs = 800;
constexpr wchar_t kPipePrefix[] = LR"(\\.\pipe\Pulse.LumiLink.)";

Reply Failure(const wchar_t* error) {
    return {false, {}, error};
}

bool AbsoluteDrivePath(std::wstring_view path) {
    if (path.starts_with(LR"(\\?\)")) path.remove_prefix(4);
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    const auto drive = path.front();
    return (drive >= L'A' && drive <= L'Z') || (drive >= L'a' && drive <= L'z');
}

bool ValidOptions(const Options& options) {
    return AbsoluteDrivePath(options.helper_path) && AbsoluteDrivePath(options.state_dir) &&
           options.helper_path.find(L'\0') == std::wstring::npos &&
           options.state_dir.find(L'\0') == std::wstring::npos &&
           options.bind.find(L'\0') == std::wstring::npos && options.port != 0 &&
           (!options.lan_test || (options.isolated && !options.require_existing_state && !options.bind.empty())) &&
           (options.borrowed_state.empty() || (options.lan_test && AbsoluteDrivePath(options.borrowed_state) &&
               options.borrowed_state.find(L'\0') == std::wstring::npos));
}

std::wstring AbsolutePath(std::wstring_view input) {
    const auto path = path::StripExtendedPathPrefix(input);
    std::wstring absolute(32768, L'\0');
    const DWORD size = GetFullPathNameW(path.c_str(), static_cast<DWORD>(absolute.size()), absolute.data(), nullptr);
    if (!size || size >= absolute.size()) return {};
    absolute.resize(size);
    while (absolute.size() > 3 && absolute.back() == L'\\') absolute.pop_back();
    return absolute;
}

std::wstring CanonicalPath(const std::wstring& path) {
    if (path.empty()) return {};
    const auto extended = LR"(\\?\)" + path;
    Handle file(CreateFileW(extended.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!file) return {};
    std::wstring final_path(32768, L'\0');
    const DWORD size = GetFinalPathNameByHandleW(file.Get(), final_path.data(), static_cast<DWORD>(final_path.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!size || size >= final_path.size()) return {};
    final_path.resize(size);
    return path::StripExtendedPathPrefix(final_path);
}

std::wstring StatePath(const std::wstring& input) {
    std::filesystem::path current(AbsolutePath(input)), tail;
    // Resolve any aliases in the existing prefix, even when the profile is new.
    while (!current.empty()) {
        if (const auto canonical = CanonicalPath(current.wstring()); !canonical.empty())
            return tail.empty() ? canonical : (std::filesystem::path(canonical) / tail).wstring();
        const auto parent = current.parent_path();
        if (parent == current) break;
        tail = tail.empty() ? current.filename() : current.filename() / tail;
        current = parent;
    }
    return {};
}

std::wstring ProcessImage(HANDLE process) {
    std::wstring image(32768, L'\0');
    DWORD size = static_cast<DWORD>(image.size());
    if (!QueryFullProcessImageNameW(process, 0, image.data(), &size)) return {};
    image.resize(size);
    return CanonicalPath(path::StripExtendedPathPrefix(image));
}

bool OrdinaryToken(HANDLE process) {
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw_token)) return false;
    Handle token(raw_token);
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    if (!GetTokenInformation(token.Get(), TokenElevation, &elevation, sizeof(elevation), &size) ||
        elevation.TokenIsElevated) return false;
    GetTokenInformation(token.Get(), TokenIntegrityLevel, nullptr, 0, &size);
    if (!size) return false;
    std::vector<BYTE> buffer(size);
    if (!GetTokenInformation(token.Get(), TokenIntegrityLevel, buffer.data(), size, &size)) return false;
    const auto sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buffer.data())->Label.Sid;
    if (!IsValidSid(sid) || !*GetSidSubAuthorityCount(sid)) return false;
    const DWORD integrity = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);
    return integrity >= SECURITY_MANDATORY_MEDIUM_RID && integrity < SECURITY_MANDATORY_HIGH_RID;
}

std::wstring PipeKey(const std::wstring& sid, DWORD session, const std::wstring& state, const Options& options) {
    std::wstring normalized(state.size(), L'\0');
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, state.data(), static_cast<int>(state.size()),
                       normalized.data(), static_cast<int>(normalized.size()), nullptr, nullptr, 0)) return {};
    const auto* mode = options.lan_test ? L"lan-test" : options.isolated ? L"test" : L"normal";
    const auto key = sid + L"\n" + std::to_wstring(session) + L"\n" + mode + L"\n" + normalized;
    std::array<UCHAR, 32> digest{};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
    const auto result = BCryptHash(algorithm, nullptr, 0,
        reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(key.data())), static_cast<ULONG>(key.size() * sizeof(wchar_t)),
        digest.data(), static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (result < 0) return {};
    std::wstring name;
    for (const auto byte : digest) {
        name += L"0123456789abcdef"[byte >> 4];
        name += L"0123456789abcdef"[byte & 15];
    }
    return name;
}

bool Alive(HANDLE process) {
    return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

DWORD Remaining(uint64_t deadline) {
    const auto now = GetTickCount64();
    return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
}

bool Cancelled(HANDLE cancel) {
    return cancel && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0;
}

DWORD Transfer(HANDLE pipe, HANDLE event, void* bytes, DWORD size, bool write,
               HANDLE cancel, uint64_t deadline) {
    auto* cursor = static_cast<char*>(bytes);
    while (size) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        if (!Remaining(deadline)) return ERROR_TIMEOUT;
        ResetEvent(event);
        OVERLAPPED overlap{};
        overlap.hEvent = event;
        DWORD count = 0;
        const BOOL complete = write ? WriteFile(pipe, cursor, size, &count, &overlap) :
                                      ReadFile(pipe, cursor, size, &count, &overlap);
        if (!complete) {
            const DWORD error = GetLastError();
            if (error != ERROR_IO_PENDING) return error;
            HANDLE waits[]{event, cancel};
            const DWORD waited = WaitForMultipleObjects(cancel ? 2 : 1, waits, FALSE, Remaining(deadline));
            if (waited == WAIT_OBJECT_0) {
                if (!GetOverlappedResult(pipe, &overlap, &count, FALSE)) return GetLastError();
            } else {
                const DWORD wait_error = waited == WAIT_TIMEOUT ? ERROR_TIMEOUT :
                    waited == WAIT_OBJECT_0 + 1 ? ERROR_CANCELLED : GetLastError();
                CancelIoEx(pipe, &overlap);
                GetOverlappedResult(pipe, &overlap, &count, TRUE);
                return wait_error;
            }
        }
        if (!count || count > size) return ERROR_BROKEN_PIPE;
        size -= count;
        cursor += count;
    }
    return ERROR_SUCCESS;
}

Reply IoFailure(DWORD error) {
    if (error == ERROR_CANCELLED) return Failure(L"cancelled");
    if (error == ERROR_TIMEOUT) return Failure(L"request_timed_out");
    return Failure(L"pipe_error");
}

std::string Envelope(uint32_t id, std::string_view command) {
    std::string request = "{\"version\":1,\"id\":" + std::to_string(id) + ",\"command\":";
    request += command;
    request += '}';
    return request;
}

Reply DecodeReply(const std::string& body, uint32_t id) {
    json::Value decoded;
    if (!json::Parse(body, decoded, nullptr, {kMaxFrame})) return Failure(L"protocol_error");
    const auto* version = decoded.find("version");
    const auto* reply_id = decoded.find("id");
    const auto* ok = decoded.find("ok");
    int64_t integer = 0;
    if (!version || !version->get_int(integer, 1, 1) ||
        !reply_id || !reply_id->get_int(integer, id, id) || !ok || !ok->is_bool())
        return Failure(L"protocol_error");
    const auto* data = decoded.find("data");
    const auto* error = decoded.find("error");
    if (ok->as_bool() && data && !error) return {true, json::Serialize(*data), {}};
    if (!ok->as_bool() && error && error->is_string() && !error->as_string().empty() && !data)
        return {false, {}, json::Wide(error->as_string())};
    return Failure(L"protocol_error");
}

Reply Exchange(HANDLE pipe, uint32_t id, std::string request, HANDLE cancel, uint64_t deadline) {
    // The Windows x64 wire length is a little-endian uint32_t.
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return Failure(L"pipe_error");
    auto size = static_cast<uint32_t>(request.size());
    DWORD error = Transfer(pipe, event.Get(), &size, sizeof(size), true, cancel, deadline);
    if (!error) error = Transfer(pipe, event.Get(), request.data(), size, true, cancel, deadline);
    if (!error) error = Transfer(pipe, event.Get(), &size, sizeof(size), false, cancel, deadline);
    if (error) return IoFailure(error);
    if (!size || size > kMaxFrame) return Failure(L"protocol_error");
    std::string response(size, '\0');
    error = Transfer(pipe, event.Get(), response.data(), size, false, cancel, deadline);
    return error ? IoFailure(error) : DecodeReply(response, id);
}

class LaunchMutex {
public:
    ~LaunchMutex() { if (owned_) ReleaseMutex(handle_.Get()); }

    bool Lock(const std::wstring& name, HANDLE cancel, uint64_t deadline) {
        CurrentUserSecurityAttributes security;
        if (!security) return false;
        handle_.Reset(CreateMutexW(security.get(), FALSE, name.c_str()));
        if (!handle_) return false;
        const HANDLE waits[]{cancel, handle_.Get()};
        const DWORD waited = WaitForMultipleObjects(2, waits, FALSE, Remaining(deadline));
        owned_ = waited == WAIT_OBJECT_0 + 1 || waited == WAIT_ABANDONED_0 + 1;
        return owned_;
    }
    bool Locked() const { return owned_; }

private:
    Handle handle_;
    bool owned_ = false;
};

class Transport {
public:
    Transport(const Options& options, HANDLE stop, std::mutex& peer_mutex, Handle& last_peer)
        : options_(options), stop_(stop), peer_mutex_(peer_mutex), last_peer_(last_peer) {}

    Reply Request(std::string_view command, uint64_t request_deadline) {
        if (!Remaining(request_deadline)) return Failure(L"request_timed_out");
        json::Value value;
        if (!json::Parse(command, value, nullptr, {kMaxFrame, 63}) || !value.is_object() ||
            value.get_string("action").empty()) return Failure(L"invalid_command");
        if (pipe_.empty()) {
            if (const auto* error = Initialize()) return Failure(error);
        }
        const auto id = NextId();
        auto request = Envelope(id, command);
        if (request.size() > kMaxFrame) return Failure(L"invalid_command");
        Handle connection;
        const auto connect_deadline = (std::min)(request_deadline, GetTickCount64() + kConnectTimeoutMs);
        if (const auto* error = Connect(connection, connect_deadline)) return Failure(error);
        // A failure after writing begins is ambiguous. Never replay a command.
        const auto exchange_deadline = (std::min)(request_deadline, GetTickCount64() + kExchangeTimeoutMs);
        return Exchange(connection.Get(), id, std::move(request), stop_, exchange_deadline);
    }

    void Shutdown() {
        // Never discover a replacement helper on shutdown. Process handles pin
        // the identity even if a new process has already reused the pipe name.
        const HANDLE expected = last_peer_ ? last_peer_.Get() : launched_.Get();
        const auto deadline = GetTickCount64() + kShutdownTimeoutMs;
        while (!pipe_.empty() && Alive(expected) && Remaining(deadline)) {
            auto connection = OpenPipe();
            if (connection) {
                if (Matches(connection.Get(), expected)) {
                    const uint32_t id = NextId();
                    Exchange(connection.Get(), id, Envelope(id, R"({"action":"shutdown"})"), nullptr, deadline);
                }
                return;
            }
            const DWORD error = GetLastError();
            if (error != ERROR_PIPE_BUSY && error != ERROR_FILE_NOT_FOUND) return;
            WaitForSingleObject(expected, (std::min)(Remaining(deadline), DWORD{20}));
        }
    }

private:
    const wchar_t* Initialize() {
        if (Cancelled(stop_)) return L"cancelled";
        helper_ = CanonicalPath(AbsolutePath(options_.helper_path));
        if (helper_.empty()) return L"helper_missing";
        const auto state = StatePath(options_.state_dir);
        const auto client = ProcessImage(GetCurrentProcess());
        if (state.empty() || client.empty()) return L"invalid_options";
        sid_ = CurrentUserSidString();
        if (sid_.empty() || !ProcessIdToSessionId(GetCurrentProcessId(), &session_) || !session_ ||
            !OrdinaryToken(GetCurrentProcess())) return L"peer_rejected";
        const auto key = PipeKey(sid_, session_, state, options_);
        if (key.empty() || BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&id_), sizeof(id_),
            BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return L"pipe_error";
        launcher_ = L"Local\\Pulse.LumiLink.Launch." + key;
        const auto pipe = std::wstring(kPipePrefix) + key;
        command_line_ = QuoteWindowsArgument(helper_) + L" --pulse-host --pulse-pipe " + QuoteWindowsArgument(pipe) +
            L" --pulse-client " + QuoteWindowsArgument(client) + L" --state " + QuoteWindowsArgument(state);
        if (options_.isolated) command_line_ += L" --pulse-test";
        if (options_.lan_test) command_line_ += L" --pulse-lan-test";
        if (!options_.borrowed_state.empty())
            command_line_ += L" --pulse-borrow-state " + QuoteWindowsArgument(options_.borrowed_state);
        if (options_.require_existing_state) command_line_ += L" --pulse-existing-state";
        if (options_.clipboard_at_start) command_line_ += L" --pulse-start-clipboard";
        const auto bind = options_.isolated && !options_.lan_test ? L"127.0.0.1" : options_.bind;
        if (!bind.empty()) command_line_ += L" --bind " + QuoteWindowsArgument(bind);
        command_line_ += L" --port " + std::to_wstring(options_.port);
        pipe_ = pipe;
        return nullptr;
    }

    uint32_t NextId() {
        if (++id_ == 0) ++id_;
        return id_;
    }

    Handle OpenPipe() const {
        return Handle(CreateFileW(pipe_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
    }

    bool Matches(HANDLE connection, HANDLE process) const {
        ULONG pid = 0, pipe_session = 0;
        DWORD process_session = 0;
        return Alive(process) && GetNamedPipeServerProcessId(connection, &pid) && pid == GetProcessId(process) &&
               GetNamedPipeServerSessionId(connection, &pipe_session) && pipe_session == session_ &&
               ProcessIdToSessionId(pid, &process_session) && process_session == session_ &&
               ProcessUserSidString(process) == sid_ && OrdinaryToken(process) &&
               ProcessImage(process) == helper_ && Alive(process);
    }

    bool Launch() {
        if (Cancelled(stop_)) return false;
        auto command = command_line_;
        const auto directory = std::filesystem::path(helper_).parent_path();
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(helper_.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, directory.c_str(), &startup, &info)) return false;
        Handle thread(info.hThread);
        launched_.Reset(info.hProcess);
        return true;
    }

    const wchar_t* Connect(Handle& connection, uint64_t deadline) {
        LaunchMutex launch_guard;
        bool started = false;
        while (!Cancelled(stop_) && Remaining(deadline)) {
            connection = OpenPipe();
            if (connection) {
                ULONG pid = 0;
                if (!GetNamedPipeServerProcessId(connection.Get(), &pid) || !pid) return L"peer_rejected";
                Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
                if (!process || !Matches(connection.Get(), process.Get())) return L"peer_rejected";
                const std::lock_guard lock(peer_mutex_);
                last_peer_ = std::move(process);
                return nullptr;
            }
            const DWORD error = GetLastError();
            if (error == ERROR_ACCESS_DENIED) return L"peer_rejected";
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY) return L"pipe_error";
            if (started && !Alive(launched_.Get())) return L"helper_start_failed";
            if (error == ERROR_FILE_NOT_FOUND && !Alive(last_peer_.Get()) && !Alive(launched_.Get())) {
                if (!launch_guard.Locked()) {
                    if (!launch_guard.Lock(launcher_, stop_, deadline))
                        return Cancelled(stop_) ? L"cancelled" : L"helper_unavailable";
                    continue; // Probe again after taking the cross-process launch lock.
                }
                if (!Launch()) return Cancelled(stop_) ? L"cancelled" : L"helper_start_failed";
                started = true;
            }
            WaitForSingleObject(stop_, (std::min)(Remaining(deadline), DWORD{20}));
        }
        return Cancelled(stop_) ? L"cancelled" : L"helper_unavailable";
    }

    const Options& options_;
    HANDLE stop_;
    std::wstring sid_, helper_, launcher_, pipe_, command_line_;
    DWORD session_ = 0;
    uint32_t id_ = 0;
    Handle launched_;
    std::mutex& peer_mutex_;
    Handle& last_peer_;
};
} // namespace

struct Client::Impl {
    struct Work {
        std::string command;
        std::function<void(Reply)> complete;
        uint64_t deadline = 0;
    };

    Options options;
    Handle stop, last_peer;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Work> queue;
    std::thread worker;
    bool accepting = false;
    bool shutdown_helper = false;

    void Run() {
        Transport transport(options, stop.Get(), mutex, last_peer);
        for (;;) {
            Work work;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [this] { return !accepting || !queue.empty(); });
                if (queue.empty()) break;
                work = std::move(queue.front());
                queue.pop_front();
            }
            Reply reply;
            try {
                reply = Cancelled(stop.Get()) ? Failure(L"cancelled") : transport.Request(work.command, work.deadline);
            }
            catch (...) { reply = Failure(L"pipe_error"); }
            try { work.complete(std::move(reply)); }
            catch (...) { /* A callback must not terminate the transport or strand later requests. */ }
        }
        if (shutdown_helper) {
            try { transport.Shutdown(); }
            catch (...) { /* Never terminate a helper process or other component on a pipe error. */ }
        }
    }
};

Client::Client() : impl_(std::make_unique<Impl>()) {}
Client::~Client() { Stop(); }

bool Client::Start(const Options& options) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->worker.joinable() || !ValidOptions(options)) return false;
    impl_->stop.Reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!impl_->stop) return false;
    try {
        impl_->options = options;
        impl_->shutdown_helper = false;
        impl_->accepting = true;
        impl_->worker = std::thread([state = impl_.get()] { state->Run(); });
        return true;
    } catch (...) {
        impl_->accepting = false;
        impl_->stop.Reset();
        return false;
    }
}

bool Client::Request(std::string command_json, std::function<void(Reply)> callback) {
    if (command_json.empty() || command_json.size() > kMaxFrame || !callback) return false;
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->accepting || impl_->queue.size() >= kMaxQueuedRequests) return false;
        const auto deadline = GetTickCount64() + kConnectTimeoutMs + kExchangeTimeoutMs;
        try { impl_->queue.push_back({std::move(command_json), std::move(callback), deadline}); }
        catch (...) { return false; }
    }
    impl_->wake.notify_one();
    return true;
}

bool Client::AllowHelperForeground() {
    const std::lock_guard lock(impl_->mutex);
    if (!impl_->accepting || !Alive(impl_->last_peer.Get())) return false;
    const DWORD pid = GetProcessId(impl_->last_peer.Get());
    return pid && AllowSetForegroundWindow(pid);
}

void Client::Stop(bool shutdown_helper) {
    {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->worker.joinable()) return;
        impl_->accepting = false;
        impl_->shutdown_helper = shutdown_helper;
        SetEvent(impl_->stop.Get());
    }
    impl_->wake.notify_one();
    impl_->worker.join();
    const std::lock_guard lock(impl_->mutex);
    impl_->last_peer.Reset();
    impl_->stop.Reset();
}

} // namespace pulse::phone_link

#endif
