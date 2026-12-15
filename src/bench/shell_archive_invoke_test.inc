// Two independent providers run on the real host STAs. The slow query can
// finish only when the archive command starts, or when its own deadline expires.
namespace archive_fixture {
HWND main_window = nullptr;
HANDLE started = nullptr;
HANDLE resume = nullptr;
DWORD stall_limit_ms = 6000;
enum class Mode { Partial, Stalled, Dialog, ActiveIo, Normal };
Mode mode = Mode::Partial;
bool selected = false;
bool site_is_local = false;
bool owner_is_local = false;
bool coordinator_pumped = false;
bool slow_released = false;
unsigned calls = 0;

struct Menu final : IContextMenu {
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        if (!value) return E_POINTER;
        *value = nullptr;
        if (iid != IID_IUnknown && iid != IID_IContextMenu) return E_NOINTERFACE;
        *value = static_cast<IContextMenu*>(this);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCommandString(UINT_PTR, UINT, UINT*, CHAR*, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryContextMenu(HMENU, UINT, UINT, UINT, UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE InvokeCommand(CMINVOKECOMMANDINFO* info) override {
        ++calls;
        SetEvent(started);
        if (mode == Mode::Stalled) {
            WaitForSingleObject(resume, stall_limit_ms);
            return S_OK;
        }
        if (mode == Mode::Dialog) {
            HWND dialog = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"",
                WS_POPUP, -30000, -30000, 16, 16, info->hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!dialog) return E_FAIL;
            ShowWindow(dialog, SW_SHOWNOACTIVATE);
            Sleep(700);
            DestroyWindow(dialog);
            return S_OK;
        }
        if (mode == Mode::ActiveIo) {
            HANDLE read_end = nullptr, write_end = nullptr;
            if (!CreatePipe(&read_end, &write_end, nullptr, 4096)) return E_FAIL;
            bool ok = true;
            for (DWORD i = 0; i < 18 && ok; ++i) {
                DWORD transferred = 0;
                ok = WriteFile(write_end, &i, sizeof(i), &transferred, nullptr) && transferred == sizeof(i);
                Sleep(40);
            }
            CloseHandle(write_end);
            CloseHandle(read_end);
            return ok ? S_OK : E_FAIL;
        }
        if (mode == Mode::Normal) return S_OK;
        if (info->hwnd && info->hwnd != main_window &&
            GetWindowThreadProcessId(info->hwnd, nullptr) == GetCurrentThreadId()) {
            EnableWindow(info->hwnd, FALSE);
            owner_is_local = IsWindowEnabled(main_window) && !IsWindowEnabled(info->hwnd);
            EnableWindow(info->hwnd, TRUE);
        }
        // A provider can synchronously call back to its session STA even if
        // the archive command itself is executing on another thread.
        Sleep(30);
        DWORD_PTR result = 0;
        coordinator_pumped = SendMessageTimeoutW(main_window, WM_NULL, 0, 0, SMTO_BLOCK, 600, &result) != 0;
        return S_OK;
    }
} menu;

std::vector<pulse::shell::CtxHandlerDesc> Enumerate(bool, const std::wstring&,
                                                    const std::vector<std::wstring>&) {
    auto handlers = MultiEnumerate(false, {}, {});
    handlers[0].name = L"WinRAR";
    handlers[1].name = L"Slow provider";
    if (mode != Mode::Partial) handlers.resize(1);
    return handlers;
}

void Capture(uint32_t sid, const std::vector<CtxItemOut>& rows, uint32_t flags,
             const std::vector<std::wstring>&, const std::vector<pulse::ipc::CtxHandlerStatus>&) {
    if (selected || (mode == Mode::Partial && !(flags & CTX_ITEMS_PARTIAL)) || rows.empty()) return;
    selected = true;
    auto* msg = new CtxInvokeMsg{901, rows.front().id, rows.front().verb, rows.front().text};
    PostCtxMessage(sid, WM_CTX_INVOKE, 0, reinterpret_cast<LPARAM>(msg));
}
} // namespace archive_fixture

namespace pulse::shell {
static HRESULT ArchiveQuery(const CtxHandlerDesc& desc, const CtxBind&, HWND owner, UINT first, UINT last,
                            UINT, CtxHandlerSlot& slot, std::atomic<int>*) {
    if (!archive_fixture) return E_FAIL;
    if (desc.name == L"Slow provider") {
        ::archive_fixture::slow_released = WaitForSingleObject(::archive_fixture::started, 2200) == WAIT_OBJECT_0;
        return E_FAIL;
    }
    ::archive_fixture::site_is_local = owner && owner != ::archive_fixture::main_window &&
        GetWindowThreadProcessId(owner, nullptr) == GetCurrentThreadId();
    slot.menu = &::archive_fixture::menu;
    slot.id_first = first;
    slot.id_last = last;
    slot.clsid = desc.clsid_text;
    slot.name = desc.name;
    slot.hmenu = CreatePopupMenu();
    return slot.hmenu && AppendMenuW(slot.hmenu, MF_STRING, first + 2, L"Extract here") ? S_OK : E_FAIL;
}
} // namespace pulse::shell

static DWORD WINAPI BlockedRelease(void* param) {
    const auto* worker = static_cast<const HandlerWorker*>(param);
    SetEvent(worker->done_event);
    WaitForSingleObject(worker->exit_event, 4000);
    WaitForSingleObject(archive_fixture::resume, 7000);
    return 0;
}

static int ArchiveInvokeTest(bool production_timing = false) {
    using namespace archive_fixture;
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        std::fflush(stdout);
        if (!ok) ++failures;
    };
    started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    main_window = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"", WS_POPUP, 0, 0, 1, 1,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!started || !main_window) return 2;
    pulse::shell::archive_fixture = true;
    auto* data = new CtxSessionData;
    data->paths = {L"C:\\isolated-test.zip"};
    data->session_id = 801;
    data->owner = main_window;
    { std::lock_guard lock(g_ctx_mutex); g_ctx_sessions[data->session_id] = {}; }
    CtxSessionApi api;
    api.enumerate = Enumerate;
    api.send_items = Capture;
    const auto begin = GetTickCount64();
    CtxSessionThreadImpl(data, api);
    std::printf("archive session elapsed_ms=%llu\n", GetTickCount64() - begin);
    check(selected && calls == 1, "one actual IContextMenu invocation from the partial menu");
    check(slow_released, "a ready archive command runs before the unrelated provider returns");
    check(site_is_local && owner_is_local, "archive site and command use a local owner and cannot disable Pulse");
    check(coordinator_pumped, "the joining STA services synchronous provider callbacks");
    check(g_ctx_sessions.empty() && g_abandoned_threads.empty() && events.empty(), "session reclaims its workers");
    for (const auto* name : {L"Bandizip", L"7-Zip", L"NanaZip"}) {
        pulse::shell::CtxHandlerDesc provider;
        provider.name = name;
        check(pulse::shell::ArchiveProvider(provider), "archive provider receives isolated ownership");
    }
    CtxItemOut row;
    row.text = L"解压到当前文件夹";
    check(pulse::shell::ArchiveRow(row), "a localized extract item is recognized without a vendor name");
    row.text = L"Copy as path";
    check(!pulse::shell::ArchiveRow(row), "ordinary commands keep their original owner");
    resume = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!resume) return 2;
    HANDLE reader = nullptr;
    if (!CreatePipe(&reader, &g.pipe, nullptr, 4096)) return 2;
    auto take_reply = [&](HRESULT expected) {
        DWORD size = 0;
        MsgHeader h{};
        if (!PeekNamedPipe(reader, nullptr, 0, nullptr, &size, nullptr) || size < sizeof(h) ||
            !PipeRead(reader, reinterpret_cast<uint8_t*>(&h), sizeof(h)) ||
            h.type != RSP_DONE || h.request_id != 901 || h.payload_size != size - sizeof(h)) return false;
        std::vector<uint8_t> bytes(h.payload_size);
        if (!PipeRead(reader, bytes.data(), h.payload_size)) return false;
        PayloadReader result(bytes.data(), bytes.size());
        uint32_t hr = 0;
        return result.GetU32(hr) && hr == static_cast<uint32_t>(expected);
    };
    const auto invoke = [&](Mode what, uint32_t sid) {
        selected = false;
        mode = what;
        auto* job = new CtxSessionData;
        job->paths = {L"C:\\isolated-test.zip"};
        job->session_id = sid;
        job->owner = main_window;
        { std::lock_guard lock(g_ctx_mutex); g_ctx_sessions[sid] = {}; }
        if (!production_timing) api.archive_quiet_ms = 160;
        CtxSessionThreadImpl(job, api);
    };
    if (production_timing) stall_limit_ms = kArchiveQuietMs * 3;
    const auto stall_start = GetTickCount64();
    invoke(Mode::Stalled, 802);
    const auto stalled_ms = GetTickCount64() - stall_start;
    std::printf("silent invoke elapsed_ms=%llu quiet_ms=%lu\n", stalled_ms, api.archive_quiet_ms);
    check(stalled_ms >= api.archive_quiet_ms && stalled_ms < stall_limit_ms,
          "a silent provider is detached after a full quiet interval");
    if (production_timing)
        check(stalled_ms < kArchiveQuietMs + 5000,
              "initial provider activity cannot cost another full quiet interval");
    check(g_abandoned_threads.size() == 1 && take_reply(HRESULT_FROM_WIN32(ERROR_TIMEOUT)),
          "silent InvokeCommand times out once without waiting forever");
    SetEvent(resume);
    if (!g_abandoned_threads.empty()) {
        const bool ended = pulse::shell::WaitForHandler(g_abandoned_threads.front()->thread, 3000);
        check(ended, "late provider safely returns after timeout");
        if (!ended) return 2;
        MaybeRecycleHost();
    }
    DWORD extra = 0;
    check(PeekNamedPipe(reader, nullptr, 0, nullptr, &extra, nullptr) && extra == 0 &&
          g_abandoned_threads.empty() && events.empty(), "late completion cannot reply twice or leak worker handles");
    invoke(Mode::Dialog, 803);
    check(take_reply(S_OK) && g_abandoned_threads.empty(), "visible dialog survives multiple quiet intervals");
    if (!g_abandoned_threads.empty()) return 2;
    invoke(Mode::ActiveIo, 804);
    check(take_reply(S_OK) && g_abandoned_threads.empty(), "windowless I/O survives multiple quiet intervals");
    if (!g_abandoned_threads.empty()) return 2;
    invoke(Mode::Normal, 805);
    check(take_reply(S_OK) && calls == 5 && g_ctx_sessions.empty() && events.empty(),
          "a new session invokes exactly once after a stalled archive action");
    if (!g_abandoned_threads.empty()) return 2;
    ResetEvent(resume);
    std::vector<std::unique_ptr<HandlerWorker>> workers;
    auto& blocked = workers.emplace_back(std::make_unique<HandlerWorker>());
    blocked->done_event = TestEvent(nullptr, TRUE, FALSE, nullptr);
    blocked->exit_event = TestEvent(nullptr, TRUE, FALSE, nullptr);
    if (!blocked->done_event || !blocked->exit_event) return 2;
    blocked->thread = CreateThread(nullptr, 0, BlockedRelease, blocked.get(), 0, nullptr);
    if (!blocked->thread) return 2;
    if (WaitForSingleObject(blocked->done_event, 3000) != WAIT_OBJECT_0) {
        SetEvent(resume);
        JoinHandlerWorkers(workers);
        return 2;
    }
    JoinHandlerWorkers(workers);
    check(g_abandoned_threads.size() == 1, "a successful query cannot block session teardown in release");
    SetEvent(resume);
    if (!g_abandoned_threads.empty()) {
        if (!pulse::shell::WaitForHandler(g_abandoned_threads.front()->thread, 3000)) return 2;
        MaybeRecycleHost();
    }
    check(g_abandoned_threads.empty() && events.empty(), "all delayed release handles are reclaimed");
    CloseHandle(g.pipe);
    g.pipe = INVALID_HANDLE_VALUE;
    CloseHandle(reader);
    CloseHandle(resume);
    DestroyWindow(main_window);
    CloseHandle(started);
    return failures ? 1 : 0;
}
