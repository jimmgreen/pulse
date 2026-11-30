#include "network_agent_client.h"
#include "../ipc/protocol.h"
#include <algorithm>
#include <chrono>
#include <shellapi.h>
#include <string_view>

namespace pulse::index {
namespace {

using pulse::ipc::MsgHeader;
using pulse::ipc::PayloadReader;
using pulse::ipc::PayloadWriter;
using pulse::ipc::PipeRead;
using pulse::ipc::PipeWrite;

bool LocalNetworkConfigHasPossibleRoots() {
    wchar_t local_app[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, ARRAYSIZE(local_app));
    if (n == 0 || n >= ARRAYSIZE(local_app)) return false;
    std::wstring path(local_app, n);
    if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
    path += L"Pulse\\network-index.json";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
        CloseHandle(file);
        return false;
    }
    if (size.QuadPart > 65536) {
        CloseHandle(file);
        return true;
    }
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const BOOL ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    CloseHandle(file);
    if (!ok) return true;
    bytes.resize(read);
    return bytes.find("\"path\"") != std::string::npos;
}

bool AgentPipePresent(const std::wstring& pipe_name) {
    if (pipe_name.empty()) return false;
    if (WaitNamedPipeW(pipe_name.c_str(), 1) != FALSE) return true;
    return GetLastError() == ERROR_PIPE_BUSY;
}

std::vector<uint8_t> QueryPayload(const Query& query) {
    PayloadWriter writer;
    uint32_t flags = 0;
    if (query.rank) flags |= 1u;
    if (query.folders_only) flags |= 2u;
    if (query.sort_desc) flags |= 4u;
    writer.PutU32(flags);
    writer.PutU32(static_cast<uint32_t>(query.sort));
    writer.PutU32(static_cast<uint32_t>(query.limit));
    writer.PutU32(static_cast<uint32_t>(query.offset));
    writer.PutString(query.needle);
    writer.PutString(query.path_prefix);
    return writer.data();
}

bool ReadFrame(HANDLE pipe, uint32_t& type, uint32_t& id, std::vector<uint8_t>& payload) {
    MsgHeader header{};
    if (!PipeRead(pipe, reinterpret_cast<uint8_t*>(&header), sizeof(header)) ||
        header.magic != agent::kMagic || header.payload_size > agent::kMaxPayload) return false;
    payload.resize(header.payload_size);
    if (!payload.empty() && !PipeRead(pipe, payload.data(), header.payload_size)) return false;
    type = header.type;
    id = header.request_id;
    return true;
}

} // namespace

std::wstring NetworkAgentClient::ExePath() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash) return L"Pulse.Index.exe";
    return std::wstring(path, slash + 1) + L"Pulse.Index.exe";
}

bool NetworkAgentClient::EnsureAgent() {
    if (pipe_name_.empty()) return false;
    if (agent_process_ && WaitForSingleObject(agent_process_, 0) == WAIT_TIMEOUT) return true;
    if (agent_process_) {
        CloseHandle(agent_process_);
        agent_process_ = nullptr;
    }
    // The agent is a per-session singleton (see RunAgent in network_agent_main.cpp). It may be
    // owned by another Pulse window or outlive the Pulse instance that started it. Spawning a
    // duplicate would exit immediately and cause a respawn loop on every request (and a
    // flickering AppStarting cursor), so reuse whichever agent currently holds the singleton.
    const auto singleton = agent::SingletonName();
    if (singleton.empty()) return false;
    if (HANDLE existing = OpenMutexW(SYNCHRONIZE, FALSE, singleton.c_str())) {
        CloseHandle(existing);
        return true;
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) return true; // exists, owned by an elevated agent
    // A crashing agent must not be relaunched on every 1 s status poll.
    const ULONGLONG now = GetTickCount64();
    if (last_spawn_tick_ && now - last_spawn_tick_ < kRespawnBackoffMs) return false;
    const std::wstring exe = ExePath();
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    STARTUPINFOW startup{ sizeof(startup) };
    startup.dwFlags = STARTF_FORCEOFFFEEDBACK; // background helper: no AppStarting cursor
    PROCESS_INFORMATION process{};
    std::wstring command = L"\"" + exe + L"\" --network-agent";
    last_spawn_tick_ = now;
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process)) return false;
    CloseHandle(process.hThread);
    agent_process_ = process.hProcess;
    return true;
}

bool NetworkAgentClient::OpenPipe(HANDLE& pipe) {
    pipe = INVALID_HANDLE_VALUE;
    if (pipe_name_.empty()) return false;
    const auto open = [&] {
        return CreateFileW(pipe_name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    };
    // Missing (agent still starting, or between instances) and busy endpoints
    // are transient. Retrying for a bounded time keeps the first search after
    // launch from failing with ERROR_CONNECTION_ABORTED (1236).
    const ULONGLONG deadline = GetTickCount64() + kOpenPipeWaitMs;
    for (;;) {
        pipe = open();
        if (pipe != INVALID_HANDLE_VALUE) break;
        const DWORD error = GetLastError();
        const ULONGLONG now = GetTickCount64();
        if (!running_ || now >= deadline) return false;
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY) return false;
        // The agent this client started has exited: its pipe will never appear.
        if (error == ERROR_FILE_NOT_FOUND && agent_process_ &&
            WaitForSingleObject(agent_process_, 0) != WAIT_TIMEOUT) return false;
        const DWORD slice = static_cast<DWORD>((std::min)(deadline - now, ULONGLONG{100}));
        if (error == ERROR_PIPE_BUSY) {
            if (!WaitNamedPipeW(pipe_name_.c_str(), slice)) Sleep(slice);
        } else {
            Sleep(slice);
        }
    }
    if (agent::AuthorizedServer(pipe)) return true;
    CloseHandle(pipe);
    pipe = INVALID_HANDLE_VALUE;
    return false;
}

bool NetworkAgentClient::Request(uint32_t type, uint32_t id,
                                 const std::vector<uint8_t>& payload,
                                 uint32_t& response_type,
                                 std::vector<uint8_t>& response) {
    std::lock_guard<std::mutex> request_lock(request_mu_);
    if (!running_ || !EnsureAgent()) return false;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    if (!OpenPipe(pipe)) return false;
    {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        if (!running_) {
            CloseHandle(pipe);
            return false;
        }
        active_pipe_ = pipe;
    }
    const auto close_pipe = [this, pipe] {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        if (active_pipe_ != pipe) return;
        active_pipe_ = INVALID_HANDLE_VALUE;
        CloseHandle(pipe);
    };
    // Cancel a silent peer on the owning I/O thread; retain normal handle ownership.
    struct Deadline {
        struct State {
            HANDLE thread = nullptr;
            std::atomic<bool> stopped{false};
        } state;
        HANDLE timer = nullptr;

        static VOID CALLBACK OnTimer(PVOID param, BOOLEAN) {
            auto* st = static_cast<State*>(param);
            if (st && !st->stopped.load(std::memory_order_acquire) && st->thread) {
                CancelSynchronousIo(st->thread);
            }
        }

        Deadline() {
            if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                                 &state.thread, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                return;
            }
            if (!CreateTimerQueueTimer(&timer, nullptr, &Deadline::OnTimer, &state,
                                       5000, 15, WT_EXECUTEINTIMERTHREAD)) {
                CloseHandle(state.thread);
                state.thread = nullptr;
                timer = nullptr;
            }
        }

        ~Deadline() {
            state.stopped.store(true, std::memory_order_release);
            if (timer) {
                DeleteTimerQueueTimer(nullptr, timer, INVALID_HANDLE_VALUE);
                timer = nullptr;
            }
            if (state.thread) {
                CloseHandle(state.thread);
                state.thread = nullptr;
            }
        }
    } deadline;
    if (!deadline.state.thread) { close_pipe(); return false; }
    const MsgHeader header = agent::MakeHeader(type, id, static_cast<uint32_t>(payload.size()));
    const bool sent = PipeWrite(pipe, reinterpret_cast<const uint8_t*>(&header), sizeof(header)) &&
                      (payload.empty() || PipeWrite(pipe, payload.data(), static_cast<DWORD>(payload.size())));
    if (!sent) {
        close_pipe();
        return false;
    }
    uint32_t response_id = 0;
    const bool received = ReadFrame(pipe, response_type, response_id, response) && response_id == id;
    close_pipe();
    return received;
}

void NetworkAgentClient::Start(HWND notify, UINT status_msg, UINT search_msg) {
    Stop();
    notify_ = notify;
    status_msg_ = status_msg;
    search_msg_ = search_msg;
    running_ = true;
    search_thread_ = std::thread([this] { SearchLoop(); });
}

void NetworkAgentClient::Stop() {
    {
        // Under search_mu_ so SearchLoop cannot miss the wake.
        std::lock_guard<std::mutex> lock(search_mu_);
        running_ = false;
    }
    search_cv_.notify_all();
    {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        if (active_pipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(active_pipe_);
            active_pipe_ = INVALID_HANDLE_VALUE;
        }
    }
    if (search_thread_.joinable()) CancelSynchronousIo(search_thread_.native_handle());
    if (search_thread_.joinable()) search_thread_.join();
    std::lock_guard<std::mutex> lock(request_mu_);
    if (agent_process_) {
        // Only this client started it, so this client ends it. The host's idle
        // watch would otherwise keep it (and the index service it reconnects
        // to, which restarts a stopped service) alive for ten minutes after
        // the last window closed, looking exactly like a leaked process.
        if (WaitForSingleObject(agent_process_, 0) == WAIT_TIMEOUT) {
            TerminateProcess(agent_process_, 0);
            WaitForSingleObject(agent_process_, 1000);
        }
        CloseHandle(agent_process_);
        agent_process_ = nullptr;
    }
}

void NetworkAgentClient::SearchAsync(const Query& query, uint32_t id) {
    if (!running_) return;
    latest_search_id_.store(id);
    {
        std::lock_guard<std::mutex> lock(search_mu_);
        pending_query_ = query;
        pending_search_id_ = id;
        pending_searches_[query.session_id]={id,query};session_requests_[query.session_id]=id;
        have_pending_search_ = true;
    }
    search_cv_.notify_one();
}

// Serves searches and refreshes the roots once a second. Requests share
// request_mu_ either way, so one thread delays neither.
void NetworkAgentClient::SearchLoop() {
    auto roots_due = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(search_mu_);
    while (running_) {
        if (std::chrono::steady_clock::now() >= roots_due) {
            lock.unlock();
            RefreshRoots();
            bool empty_roots = false;
            {
                std::lock_guard<std::mutex> rlock(mu_);
                empty_roots = roots_.empty();
            }
            lock.lock();
            roots_due = std::chrono::steady_clock::now() +
                (empty_roots ? std::chrono::seconds(5) : std::chrono::seconds(1));
            continue;
        }
        search_cv_.wait_until(lock, roots_due, [this] { return !running_ || have_pending_search_; });
        if (!running_) break;
        if (!have_pending_search_) continue;
        auto next=pending_searches_.begin();
        if(next==pending_searches_.end()) {have_pending_search_=false;continue;}
        Query query = std::move(next->second.second);
        const uint32_t id = next->second.first;
        pending_searches_.erase(next);have_pending_search_=!pending_searches_.empty();
        lock.unlock();
        SearchRequest(std::move(query), id);
        lock.lock();
    }
}

void NetworkAgentClient::SearchRequest(Query query, uint32_t id) {
    uint32_t response_type = 0;
    std::vector<uint8_t> payload;
    SearchResult result;
    const bool received = Request(agent::REQ_SEARCH, id, QueryPayload(query), response_type, payload);
    {std::lock_guard lock(search_mu_);auto current=session_requests_.find(query.session_id);if(current==session_requests_.end()||current->second!=id) return;}
    auto decode = [&] {
        if (!received || response_type != agent::RSP_SEARCH) return false;
        PayloadReader reader(payload.data(), payload.size());
        uint32_t total = 0, count = 0;
        if (!reader.GetU32(total) || !reader.GetU32(count) || count > payload.size() / 28) return false;
        result.total = total;
        result.hits.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            Hit hit;
            uint32_t flags = 0, size_lo = 0, size_hi = 0, time_lo = 0, time_hi = 0;
            if (!reader.GetString(hit.path) || !reader.GetString(hit.name) || !reader.GetU32(flags) ||
                !reader.GetU32(size_lo) || !reader.GetU32(size_hi) ||
                !reader.GetU32(time_lo) || !reader.GetU32(time_hi)) return false;
            hit.is_dir = (flags & 1u) != 0;
            hit.size = (static_cast<uint64_t>(size_hi) << 32) | size_lo;
            hit.mtime = (static_cast<uint64_t>(time_hi) << 32) | time_lo;
            result.hits.push_back(std::move(hit));
        }
        return true;
    };
    if (!decode()) { result = {}; result.error = received ? ERROR_INVALID_DATA : ERROR_CONNECTION_ABORTED; }
    {
        std::lock_guard<std::mutex> lock(mu_);
        results_[id] = std::move(result);
    }
    if (notify_ && search_msg_) PostMessageW(notify_, search_msg_, id, 0);
}

bool NetworkAgentClient::TakeResult(uint32_t id, SearchResult& result) {
    std::lock_guard<std::mutex> lock(mu_);
    auto found=results_.find(id);if(found==results_.end()) return false;
    result=std::move(found->second);results_.erase(found);
    return true;
}

void NetworkAgentClient::RefreshRoots() {
    if (pipe_name_ == agent::PipeName()) {
        bool currently_empty = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            currently_empty = roots_.empty();
        }
        if (currently_empty && !LocalNetworkConfigHasPossibleRoots() && !AgentPipePresent(pipe_name_)) {
            return;
        }
    }
    uint32_t response_type = 0;
    std::vector<uint8_t> payload;
    if (!Request(agent::REQ_ROOTS, 1, {}, response_type, payload) || response_type != agent::RSP_ROOTS)
        return;
    PayloadReader reader(payload.data(), payload.size());
    uint32_t count = 0;
    if (!reader.GetU32(count)) return;
    std::vector<NetworkRootInfo> roots;
    roots.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        NetworkRootInfo root;
        uint32_t flags = 0, progress = 0, lo = 0, hi = 0;
        if (!reader.GetString(root.path) || !reader.GetU32(flags) || !reader.GetU32(progress) ||
            !reader.GetU32(lo) || !reader.GetU32(hi) || !reader.GetString(root.state) ||
            !reader.GetString(root.error)) return;
        root.online = (flags & 1u) != 0;
        root.building = (flags & 2u) != 0;
        root.watching = (flags & 4u) != 0;
        root.progress = progress;
        root.indexed_items = (static_cast<uint64_t>(hi) << 32) | lo;
        roots.push_back(std::move(root));
    }
    const auto same = [](const NetworkRootInfo& a, const NetworkRootInfo& b) {
        return a.path == b.path && a.online == b.online && a.building == b.building &&
            a.watching == b.watching && a.indexed_items == b.indexed_items &&
            a.progress == b.progress && a.state == b.state && a.error == b.error;
    };
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        changed = !std::equal(roots.begin(), roots.end(), roots_.begin(), roots_.end(), same);
        roots_ = std::move(roots);
    }
    // Polled every second: wake the window only when something changed.
    if (changed && notify_ && status_msg_) PostMessageW(notify_, status_msg_, 0, 0);
}

std::vector<NetworkRootInfo> NetworkAgentClient::Roots() const {
    std::lock_guard<std::mutex> lock(mu_);
    return roots_;
}

bool NetworkAgentClient::AddRoot(const std::wstring& path, std::wstring* error) {
    PayloadWriter writer;
    writer.PutString(path);
    uint32_t response_type = 0;
    std::vector<uint8_t> payload;
    if (!Request(agent::REQ_ADD_ROOT, 2, writer.data(), response_type, payload) ||
        response_type != agent::RSP_RESULT) return false;
    PayloadReader reader(payload.data(), payload.size());
    uint32_t ok = 0;
    std::wstring message;
    if (!reader.GetU32(ok) || !reader.GetString(message)) return false;
    if (!ok && error) *error = std::move(message);
    RefreshRoots();
    search_cv_.notify_all();
    return ok != 0;
}

bool NetworkAgentClient::RemoveRoot(const std::wstring& path, std::wstring* error) {
    PayloadWriter writer;
    writer.PutString(path);
    uint32_t response_type = 0;
    std::vector<uint8_t> payload;
    if (!Request(agent::REQ_REMOVE_ROOT, 3, writer.data(), response_type, payload) ||
        response_type != agent::RSP_RESULT) return false;
    PayloadReader reader(payload.data(), payload.size());
    uint32_t ok = 0;
    std::wstring message;
    if (!reader.GetU32(ok) || !reader.GetString(message)) return false;
    if (!ok && error) *error = std::move(message);
    RefreshRoots();
    search_cv_.notify_all();
    return ok != 0;
}

void NetworkAgentClient::Rebuild(const std::wstring& path) {
    PayloadWriter writer;
    writer.PutString(path);
    uint32_t response_type = 0;
    std::vector<uint8_t> ignored;
    Request(agent::REQ_REBUILD, 4, writer.data(), response_type, ignored);
    RefreshRoots();
    search_cv_.notify_all();
}

} // namespace pulse::index
