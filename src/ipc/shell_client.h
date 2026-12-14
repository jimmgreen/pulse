// shell_client.h — Async client for pulse_shell.exe (UI-process side).
//
// Owns the child process lifetime: pipe connects to \\.\pipe\pulse_shell_<pid>;
// on send/receive failure the child is restarted (CreateProcess) and the
// in-flight request is retried exactly once, then reported as failed.
// Callbacks run on the reader or synchronously on submit failure. A caller
// must register ownership before sending, not after the request method returns.
#pragma once
#include "protocol.h"
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pulse::ipc {

// One Explorer verb from a host-side IContextMenu session (already filtered
// by pulse_shell; see ctx_menu_util.h). Software-owned submenus arrive as a
// has_children header followed by its child rows (one level).
struct CtxMenuItem {
    uint32_t id = 0;              // host menu command id; pass back to Invoke
    bool enabled = true;
    bool separator_after = false;
    bool has_children = false;    // submenu header; id is not invokable
    bool child = false;           // row inside the preceding header's flyout
    std::wstring verb;            // canonical verb (may be empty)
    std::wstring text;
    std::wstring clsid;
    std::wstring handler;
    wchar_t mnemonic = 0;         // access key ("&X" of the raw label), 0 = none
    common::MenuIconRef icon;     // the row's app icon (MIIM_BITMAP), if any
    uint8_t depth = 0;          // preorder tree depth; legacy child rows default to 1
};

// The optional tail of an RSP_CTX_ITEMS payload.
struct CtxItemsExtra {
    std::vector<std::wstring> slow_clsids;
    std::vector<CtxHandlerStatus> handlers;  // menu order; empty from an older host
};

class ShellClient {
public:
    struct Callbacks {
        std::function<void(uint32_t id, float percent, std::wstring item,
                           uint32_t items_done, uint32_t total_items)> progress;
        std::function<void(uint32_t id, uint32_t hr, bool cancelled, std::wstring error)> done;
        // RSP_CTX_ITEMS for a REQ_CTX_QUERY; id is the query id (== session id).
        std::function<void(uint32_t id, std::vector<CtxMenuItem> items, bool partial,
                           CtxItemsExtra extra)> ctx_items;
    };

    // Invoked once after ID allocation, before any send or completion callback.
    // Only register ownership here; do not throw or perform blocking work.
    // A zero return means not accepted and this callback was not invoked.
    using Accepted = std::function<void(uint32_t)>;
    using Reserved = Accepted;
    static ShellClient& Instance();

    enum class StartMode { Eager, OnDemand };
    void Start(Callbacks cb, StartMode mode = StartMode::Eager);
    void Stop();
    bool SuspendIfIdle(ULONGLONG min_idle_ms = 0);
    // Hint only. The reader opens the pipe. Input must never wait behind a
    // concurrent connection attempt, and Submit still handles a missed hint.
    void WakeIfIdle() {
        std::unique_lock lock(send_mutex_, std::try_to_lock);
        if (!lock || !idle_suspended_ || !running_.load()) return;
        last_activity_tick_.store(GetTickCount64(), std::memory_order_relaxed);
        idle_suspended_ = false;
        lock.unlock();
        wake_cv_.notify_one();
    }

    uint32_t DeleteRecycle(const std::vector<std::wstring>& paths, const Accepted& accepted = {});
    uint32_t RealDelete(const std::vector<std::wstring>& paths, const Accepted& accepted = {});
    uint32_t RestoreRecycle(const std::vector<std::wstring>& paths, const Accepted& accepted = {});
    uint32_t Rename(const std::wstring& path, const std::wstring& new_name, const Accepted& accepted = {});
    uint32_t CreateFolder(const std::wstring& path, const Accepted& accepted = {});
    uint32_t CreateNewFile(const std::wstring& path, const Accepted& accepted = {});
    void Cancel(uint32_t id);
    void Abort(uint32_t id);
    bool Ping();

    // Explorer context-menu session. Query returns the session id; items come
    // back through Callbacks::ctx_items. Invoke completes via Callbacks::done
    // (the host closes the session afterwards). Close is fire-and-forget for
    // sessions dismissed without invoking.
    uint32_t QueryContextMenu(const std::vector<std::wstring>& paths,
                              uint32_t owner_hwnd, bool background, bool extended,
                              const std::vector<std::wstring>& disabled_clsids = {}, const Accepted& accepted = {});
    uint32_t InvokeContextMenu(uint32_t session_id, uint32_t item_id,
                               const std::wstring& verb = {},
                               const std::wstring& text = {}, const Accepted& accepted = {});
    void CloseContextMenu(uint32_t session_id);
    // One of Explorer's verbs on shell items (REQ_SHELL_VERB); empty verb =
    // the default one. Completes via Callbacks::done.
    uint32_t ShellVerb(const std::vector<std::wstring>& paths, uint32_t owner_hwnd, bool background,
                       const std::wstring& verb, const Accepted& accepted = {});
    // One shell-side file operation (REQ_SHELL_TRANSFER, op = STO_*) on shell
    // parsing names or paths: a phone's copy, move, new item or delete. Its
    // progress and completion come through Callbacks. Not retried after a
    // host restart (a copy that was half done is reported as failed).
    uint32_t ShellTransfer(uint32_t op, uint32_t flags, const std::wstring& dest,
                           const std::vector<std::wstring>& sources,
                           const std::vector<std::wstring>& names, const Accepted& accepted = {});

private:
#ifdef PULSE_SHELL_CLIENT_TEST
    friend struct ShellClientTestAccess;
#endif
#ifdef PULSE_ELEVATED_TEST_CLIENT
    friend struct ShellClientReviewTestAccess;
#endif
    ShellClient() = default;
    ~ShellClient();

    struct Connection {
        Connection() = default;
        Connection(const Connection&) = delete;
        Connection& operator=(const Connection&) = delete;
        HANDLE pipe = INVALID_HANDLE_VALUE;
        uint64_t generation = 0;
        bool retired = false; // send_mutex_ held for every access
        bool suspended_by_idle = false; // send_mutex_ held
        ~Connection() { if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe); }
    };
    struct Pending {
        uint32_t type = 0;
        uint32_t id = 0;
        std::vector<uint8_t> payload;
        bool retried = false;
        bool retrying = false; // remains in pending_ so Abort can remove it
        uint64_t generation = 0;
    };

    // retry = false: a host restart fails the request instead of resending it.
    uint32_t Submit(uint32_t type, const std::vector<uint8_t>& payload, const Accepted& accepted = {},
                    bool retry = true);
    bool EnsureConnected();
    bool SpawnChild();
    void KillChild();
    bool SendFrame(uint32_t type, uint32_t id, const std::vector<uint8_t>& payload);
    void ReaderThread();
    void RetireConnectionLocked(const std::shared_ptr<Connection>& connection);
    bool ReadFull(const std::shared_ptr<Connection>& connection, void* out, DWORD size);
    void HandleDisconnect(const std::shared_ptr<Connection>& connection);
    void FireDone(uint32_t id, uint32_t hr, bool cancelled, const std::wstring& error);
    const std::wstring& UnreachableMessage() const;

    Callbacks cb_;
    std::mutex send_mutex_;          // serializes pipe writes + reconnect
    std::mutex pending_mutex_;
    std::map<uint32_t, Pending> pending_;

    std::shared_ptr<Connection> connection_;
    uint64_t next_generation_ = 1;
    PROCESS_INFORMATION child_{};
    bool child_started_ = false;
    std::wstring last_error_;
    ULONGLONG last_spawn_try_ = 0;

    std::thread reader_;
    std::condition_variable wake_cv_;
    bool idle_suspended_ = false;
    std::atomic<ULONGLONG> last_activity_tick_{0};
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> next_id_{1};
};

} // namespace pulse::ipc
