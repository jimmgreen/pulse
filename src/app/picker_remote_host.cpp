#include "picker_remote_host.h"
#include "picker_remote_wake.h"
#include "picker_host_graphics.h"
#include "picker_host_mode.h"
#include "../ipc/picker_remote_protocol.h"
#include "../ipc/picker_transport.h"
#include "../common/picker_owner_guard.h"
#include "../common/runtime_log.h"
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <optional>
namespace pulse::picker_inprocess {
HRESULT ConfigureRemoteParent(DWORD) noexcept;
void ClearRemoteParent() noexcept;
void UseApplicationLanguageForPickerThread() noexcept;
}
namespace pulse::app {
namespace {
namespace wire = pulse::ipc::picker::remote;
using pulse::ipc::picker::Channel;
using pulse::ipc::picker::PipeHandle;
constexpr UINT kDispatch = WM_APP + 417;
std::atomic<HWND> standby_window{nullptr};
const wchar_t* OwnerStageName(PickerOwnerFailureStage stage) noexcept {
    switch (stage) {
    case PickerOwnerFailureStage::None: return L"accepted";
    case PickerOwnerFailureStage::Window: return L"window";
    case PickerOwnerFailureStage::OpenProcess: return L"open-process";
    case PickerOwnerFailureStage::ProcessTime: return L"process-lifetime";
    case PickerOwnerFailureStage::Session: return L"session-mismatch";
    case PickerOwnerFailureStage::TokenIdentity: return L"token-identity";
    case PickerOwnerFailureStage::UserMismatch: return L"user-mismatch";
    case PickerOwnerFailureStage::IntegrityMismatch: return L"integrity-mismatch";
    case PickerOwnerFailureStage::ForeignEnabled: return L"caller-disabled-owner-required";
    case PickerOwnerFailureStage::WindowIdentity: return L"window-identity-changed";
    default: return L"owner-guard";
    }
}
// Keep only the UI thread's graphics devices between adjacent warm sessions.
// No HWND, caller state or session survives with them.
class WarmDeviceLease {
public:
    void Retain() noexcept {
        if (device_ && device_->GetDeviceRemovedReason() == S_OK) return;
        Reset();
        try {
            ui::Compositor::SharedThreadDevices devices;
            if (ui::Compositor::AcquireSharedThreadDevices(devices)) device_ = devices.d3d;
        } catch (...) {
            // An optional lease must never fail the dialog's Ready callback.
        }
    }
    void Reset() noexcept {
        if (device_) ui::Compositor::ReleaseSharedThreadDevices(device_.Get());
        device_.Reset();
    }
    ~WarmDeviceLease() { Reset(); }
private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
};

struct Host {
    WarmDeviceLease* warm_devices = nullptr;
    Channel channel;
    PipeHandle parent_process;
    PulsePickerUiV2Api api{};
    uint32_t max_control_items = PULSE_PICKER_UI_V2_LEGACY_CONTROL_ITEMS;
    PulsePickerUiV2Session session = 0;
    PipeHandle cancel{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    PipeHandle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    HWND window = nullptr;
    std::mutex mutex;
    std::deque<wire::Message> incoming;
    std::atomic<bool> failed{false};
    std::jthread reader;
    pulse::ipc::picker::RequestId request{};
    bool bound = false, showing = false, done = false, hello = false;
    uint64_t last_command = 0, next_event = 0, waiting_event = 0, active_show = 0;
    std::optional<wire::Message> event_reply;
    ~Host() {
        if (warm_devices) standby_window.store(nullptr);
        if (cancel) SetEvent(cancel.Get());
        if (reader.joinable()) reader.join();
        if (session) api.Shutdown(session);
        if (window) DestroyWindow(window);
    }
    void Fail() {
        failed = true;
        if (showing && active_show) api.Close(session, active_show, HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE));
        if (!showing) done = true;
    }
    void PumpOnce() {
        MSG msg{};
        if (waiting_event) {
            // An in-process callback blocks the picker thread. Keep that
            // contract while a remote callback is outstanding: run sent
            // messages and this host window's dispatch/wake-ups, but leave the
            // picker's queued input (e.g. Enter -> FileOk) until it returns,
            // instead of raising a nested event that must be rejected.
            if (PeekMessageW(&msg, window, 0, 0, PM_REMOVE)) { DispatchMessageW(&msg); return; }
            if (PeekMessageW(&msg, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE)) { Fail(); return; }
            if (WaitPickerRemoteWake(wake.Get()) == WAIT_FAILED) Fail();
            return;
        }
        if (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        else Fail();
    }
    bool Send(const wire::Message& message) {
        std::vector<uint8_t> bytes;
        if (!wire::Encode(message, bytes)) { Fail(); return false; }
        // Neither pipe direction blocks the STA: callbacks and caller RPCs may pump.
        std::atomic<bool> complete{false};
        bool sent = false;
        std::jthread writer([&] {
            sent = static_cast<bool>(channel.SendFrame(bytes, {cancel.Get(), 10000}));
            complete = true;
            PostMessageW(window, WM_NULL, 0, 0);
            SetEvent(wake.Get());
        });
        while (!complete) PumpOnce();
        writer.join();
        if (!sent) Fail();
        return sent;
    }
    void StartReader() {
        reader = std::jthread([this] {
            try {
                while (!failed) {
                    std::vector<uint8_t> bytes; wire::Message message;
                    if (!channel.ReceiveFrame(bytes, {cancel.Get(), INFINITE}) || !wire::Decode(bytes, message)) break;
                    { std::lock_guard lock(mutex); if (incoming.size() >= 64) break; incoming.push_back(std::move(message)); }
                    if (!PostMessageW(window, kDispatch, 0, 0)) break;
                    SetEvent(wake.Get());
                }
            } catch (...) {}
            failed = true; PostMessageW(window, kDispatch, 0, 0);
            SetEvent(wake.Get());
        });
    }
    void Dispatch(wire::Message message);
    void Drain() {
        if (failed) { Fail(); return; }
        for (;;) {
            wire::Message message;
            { std::lock_guard lock(mutex); if (incoming.empty()) break; message = std::move(incoming.front()); incoming.pop_front(); }
            Dispatch(std::move(message));
            if (failed || done) break;
        }
    }
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        Host* self = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) { self = static_cast<Host*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams); SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); }
        if (msg == kDispatch && self) { try { self->Drain(); } catch (...) { self->Fail(); } return 0; }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    HRESULT Event(wire::Message message, uint32_t* response);
    static HRESULT WINAPI Callback(void* context, const PulsePickerUiV2Event* event) {
        try { wire::Message m; m.kind = wire::Kind::Event; if (!wire::FromAbi(*event, m.event)) return E_INVALIDARG; return static_cast<Host*>(context)->Event(std::move(m), nullptr); } catch (...) { return E_OUTOFMEMORY; }
    }
    static HRESULT Overwrite(void* context, const PulsePickerUiV2OverwriteEvent* event, uint32_t* response, wire::Kind kind) {
        try { wire::Message m; m.kind = kind; if (!wire::FromAbi(*event, m.event)) return E_INVALIDARG; return static_cast<Host*>(context)->Event(std::move(m), response); } catch (...) { return E_OUTOFMEMORY; }
    }
    static HRESULT WINAPI OverwriteCallback(void* c, const PulsePickerUiV2OverwriteEvent* e, uint32_t* r) { return Overwrite(c,e,r,wire::Kind::Overwrite); }
    static HRESULT WINAPI ShareCallback(void* c, const PulsePickerUiV2OverwriteEvent* e, uint32_t* r) { return Overwrite(c,e,r,wire::Kind::ShareViolation); }
};
HRESULT Host::Event(wire::Message message, uint32_t* response) {
    active_show = message.event.show_id;
    if (failed) { Fail(); return HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE); }
    if (waiting_event || next_event == UINT64_MAX) return E_UNEXPECTED;
    if (warm_devices && message.event.kind == PULSE_PICKER_UI_V2_EVENT_READY) {
        standby_window.store(reinterpret_cast<HWND>(static_cast<uintptr_t>(message.event.window)));
        warm_devices->Retain();
    }
    message.request_id = request; message.sequence = ++next_event;
    waiting_event = message.sequence; event_reply.reset();
    if (!Send(message)) { waiting_event = 0; return HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE); }
    while (!event_reply && !failed) PumpOnce();
    waiting_event = 0;
    if (failed) { Fail(); return HRESULT_FROM_WIN32(ERROR_BROKEN_PIPE); }
    const auto reply = std::move(*event_reply); event_reply.reset();
    if (response) *response = reply.response;
    return static_cast<HRESULT>(reply.hresult);
}
void Host::Dispatch(wire::Message message) {
    if (!bound) {
        if (message.kind != wire::Kind::Hello) { Fail(); return; }
        request = message.request_id; bound = true;
    }
    if (message.request_id != request || !message.sequence) { Fail(); return; }
    if (message.kind == wire::Kind::EventReply) {
        if (!waiting_event || message.sequence != waiting_event || event_reply) { Fail(); return; }
        event_reply = std::move(message); return;
    }
    if (message.sequence <= last_command) { Fail(); return; }
    last_command = message.sequence;
    wire::Message reply; reply.request_id = request; reply.sequence = message.sequence; reply.kind = wire::Kind::Reply;
    HRESULT hr = E_INVALIDARG;
    if (message.kind == wire::Kind::Hello) {
        hr = !hello && message.version == PULSE_PICKER_UI_V2_VERSION ? S_OK : E_INVALIDARG;
        if (SUCCEEDED(hr)) {
            hello = true; reply.version = api.version; reply.capabilities = api.capabilities;
            reply.features = api.implemented_features; reply.response = max_control_items;
        }
    } else if (!hello) { Fail(); return; }
    else if (message.kind == wire::Kind::SetNavigationRoot && (api.implemented_features & PULSE_PICKER_UI_V2_FEATURE_NAVIGATION_ROOT)) {
        if (!session) { PulsePickerUiV2Initialize init{sizeof(init), PULSE_PICKER_UI_V2_VERSION, {0,0}}; hr = api.Initialize(&init, &session); }
        else hr = S_OK;
        if (SUCCEEDED(hr)) hr = PulsePickerUiSetNavigationRootV2(session, {message.folder.data(), static_cast<uint32_t>(message.folder.size())});
    }
    else if (message.kind == wire::Kind::ValidateConfig || message.kind == wire::Kind::Show) {
        // Diagnostic schema: append-only numeric stages; never log paths,
        // pipe names, selections or window handles from the request.
        enum class Stage : uint32_t { Busy = 1, Owner, Initialize, PeerConfig, ValidateConfig, Show, EncodeResult };
        auto stage = Stage::Busy;
        const bool show = message.kind == wire::Kind::Show;
        const auto log_failure = [&](HRESULT error, bool ui_shown) {
            pulse::diagnostics::runtime::Event("picker_remote_command_failure", {
                {"caller_pid", GetProcessId(parent_process.Get())},
                {"stage", static_cast<uint32_t>(stage)}, {"hr", static_cast<uint32_t>(error)},
                {"show", show ? 1u : 0u}, {"ui_shown", ui_shown ? 1u : 0u}},
                pulse::diagnostics::runtime::Level::Warning);
        };
        if (showing) hr = HRESULT_FROM_WIN32(ERROR_BUSY);
        else {
            stage = Stage::Owner;
            const HWND owner = reinterpret_cast<HWND>(static_cast<uintptr_t>(message.config.owner));
            const auto checked = ValidateRemotePickerOwner(owner, parent_process.Get(), message.kind == wire::Kind::Show);
            if (checked.error || (owner && checked.owner_pid != checked.caller_pid)) {
                pulse::diagnostics::runtime::TextEvent("remote_owner_preflight", {{"stage", OwnerStageName(checked.stage)}}, {
                    {"owner_pid", checked.owner_pid}, {"caller_pid", checked.caller_pid}, {"win32", checked.error},
                    {"failure_stage", static_cast<uint32_t>(checked.stage)}, {"showing", message.kind == wire::Kind::Show ? 1u : 0u},
                    {"same_user", checked.identity.same_user ? 1u : 0u}, {"same_session", checked.identity.same_session ? 1u : 0u},
                    {"caller_integrity", checked.identity.caller_integrity}, {"owner_integrity", checked.identity.owner_integrity}});
            }
            if (checked.error) hr = HRESULT_FROM_WIN32(checked.error);
            else {
                stage = Stage::Initialize;
                if (!session) { PulsePickerUiV2Initialize init{sizeof(init), PULSE_PICKER_UI_V2_VERSION, {0,0}}; hr = api.Initialize(&init, &session); }
                else hr = S_OK;
                if (SUCCEEDED(hr) && !wire::ConfigSupportedByPeer(message.config, api.implemented_features, max_control_items)) {
                    stage = Stage::PeerConfig;
                    pulse::diagnostics::runtime::TextEvent("picker_remote_config_unsupported", {
                        {"initial_folder", message.config.initial_folder},
                        {"filename", message.config.filename}}, {
                        {"features", api.implemented_features},
                        {"max_control_items", max_control_items},
                        {"open_options", message.config.open_options},
                        {"save_options", message.config.save_options},
                        {"native_options", message.config.native_options},
                        {"label_flags", message.config.label_flags},
                        {"has_folder_policy", message.config.has_folder_policy ? 1u : 0u},
                        {"control_count", message.config.controls.size()},
                        {"property_count", message.config.properties.size()},
                        {"showing", message.kind == wire::Kind::Show ? 1u : 0u}},
                        pulse::diagnostics::runtime::Level::Warning);
                    hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
                }
                if (SUCCEEDED(hr)) {
                    stage = Stage::ValidateConfig;
                    wire::OwnedConfig config(message.config);
                    hr = api.ValidateConfig(session, &config.Get());
                    if (SUCCEEDED(hr) && message.kind == wire::Kind::Show) {
                        std::vector<wchar_t> path(PULSE_PICKER_UI_V2_MAX_UNITS + 1), paths(PULSE_PICKER_UI_V2_MAX_PACKED_UNITS + 1);
                        PulsePickerUiV2Result result{}; result.size = sizeof(result);
                        result.path = {path.data(), static_cast<uint32_t>(path.size()), 0};
                        result.paths = {paths.data(), static_cast<uint32_t>(paths.size()), 0};
                        PulsePickerUiV2Callbacks callbacks{sizeof(callbacks), 0, Callback, this, OverwriteCallback, ShareCallback};
                        showing = true; active_show = 0;
                        stage = Stage::Show;
                        hr = api.Show(session, &config.Get(), &callbacks, &result);
                        if (warm_devices) standby_window.store(nullptr);
                        showing = false; active_show = 0;
                        if (!wire::FromAbi(result, reply.result)) {
                            stage = Stage::EncodeResult;
                            log_failure(E_UNEXPECTED, (result.flags & PULSE_PICKER_UI_V2_UI_SHOWN) != 0);
                            Fail(); return;
                        }
                    }
                }
            }
        }
        if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED))
            log_failure(hr, (reply.result.flags & PULSE_PICKER_UI_V2_UI_SHOWN) != 0);
        if (message.kind == wire::Kind::Show) {
            reply.kind = wire::Kind::Terminal;
            if (!reply.result.show_id) { reply.result.status = PULSE_PICKER_UI_V2_FAILED; reply.result.terminal_hr = static_cast<uint32_t>(hr); }
        }
    } else if (message.kind == wire::Kind::GetWindow) {
        HWND hwnd = nullptr; hr = api.GetWindow(session, message.show_id, &hwnd); reply.window = reinterpret_cast<uintptr_t>(hwnd);
    } else if (message.kind == wire::Kind::Close) hr = api.Close(session, message.show_id, static_cast<HRESULT>(message.hresult));
    else if (message.kind == wire::Kind::UpdateControl) {
        if (message.control.items.size() > max_control_items) hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        else { wire::OwnedControl control(message.control); hr = api.UpdateControl(session, message.show_id, &control.Get()); }
    }
    else if (message.kind == wire::Kind::Navigate) hr = api.Navigate(session, message.show_id, {message.folder.data(), static_cast<uint32_t>(message.folder.size())});
    else if (message.kind == wire::Kind::UpdateText && (api.implemented_features & PULSE_PICKER_UI_V2_FEATURE_DYNAMIC_TEXT))
        hr = PulsePickerUiUpdateTextV2(session, message.show_id, message.text_kind, {message.text.data(), static_cast<uint32_t>(message.text.size())});
    else if (message.kind == wire::Kind::Query) {
        PulsePickerUiV2Snapshot snapshot{}; snapshot.size = sizeof(snapshot);
        hr = api.Query(session, message.show_id, message.expected_generation, &snapshot);
        if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) {
            PulsePickerUiV2Buffer* buffers[]{&snapshot.folder,&snapshot.filename,&snapshot.selection,&snapshot.candidate,&snapshot.selection_paths,&snapshot.candidate_paths};
            std::vector<wchar_t> storage[6];
            for (size_t i=0;i<6;++i) { storage[i].resize(static_cast<size_t>(buffers[i]->units)+1); buffers[i]->data=storage[i].data(); buffers[i]->capacity=static_cast<uint32_t>(storage[i].size()); }
            hr = api.Query(session, message.show_id, snapshot.generation, &snapshot);
            if (SUCCEEDED(hr) && !wire::FromAbi(snapshot, reply.snapshot)) hr = E_UNEXPECTED;
        } else if (SUCCEEDED(hr) && !wire::FromAbi(snapshot, reply.snapshot)) {
            hr = E_UNEXPECTED;
        }
    } else { Fail(); return; }
    reply.hresult = static_cast<uint32_t>(hr);
    if (!failed) Send(reply);
    if (failed) Fail();
}

std::wstring OwnExePath() {
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    path.resize(size && size < path.size() ? size : 0);
    return path;
}

std::wstring DirOf(const std::wstring& path) {
    const auto slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

int ServeConnectedSession(Channel&& channel, DWORD parent_pid, const PulsePickerUiV2Api& api,
                          uint32_t max_control_items, ULONGLONG t_start, WarmDeviceLease* warm_devices = nullptr,
                          HANDLE stop = nullptr) {
    // Declare ParentGuard BEFORE Host so ~Host() shuts down the V2 session
    // before ClearRemoteParent() clears remote_parent_pid for the next warm session.
    struct ParentGuard {
        bool armed = false;
        ~ParentGuard() {
            if (armed) pulse::picker_inprocess::ClearRemoteParent();
        }
    } parent_guard;
    Host host;
    host.warm_devices = warm_devices;
    if (!host.cancel || !host.wake) return ERROR_NOT_ENOUGH_MEMORY;
    host.parent_process.Reset(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, parent_pid));
    if (!host.parent_process) return static_cast<int>(GetLastError());
    host.channel = std::move(channel);
    if (FAILED(pulse::picker_inprocess::ConfigureRemoteParent(parent_pid))) return ERROR_INVALID_PARAMETER;
    parent_guard.armed = true;
    host.api = api;
    host.max_control_items = max_control_items;
    WNDCLASSW wc{}; wc.lpfnWndProc = Host::WindowProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"Pulse.PickerRemoteHost";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return static_cast<int>(GetLastError());
    host.window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, &host);
    if (!host.window) return static_cast<int>(GetLastError());
    const ULONGLONG t_ready = GetTickCount64();
    pulse::diagnostics::runtime::Event("picker_remote_host_ready", {
        {"parent_pid", parent_pid}, {"total_ms", t_ready - t_start}});
    host.StartReader();
    // Stop an idle client even if it keeps its dialog object alive. A modal
    // Show already in progress must return its result to the caller first.
    while (!host.done) {
        if (!stop) {
            host.PumpOnce();
            continue;
        }
        const DWORD ready = MsgWaitForMultipleObjectsEx(1, &stop, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (ready != WAIT_OBJECT_0 + 1) break;
        MSG msg{};
        if (!PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) continue;
        if (msg.message == WM_QUIT) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return host.failed ? ERROR_BROKEN_PIPE : ERROR_SUCCESS;
}
}
int RunPickerRemoteHost(const std::wstring& pipe, DWORD parent_pid) {
    try {
        const ULONGLONG t0 = GetTickCount64();
        PipeHandle parent_process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, parent_pid));
        if (!parent_process) return static_cast<int>(GetLastError());
        Channel channel;
        const auto connected = pulse::ipc::picker::Connect(pipe, parent_process.Get(), channel);
        const ULONGLONG t_connect = GetTickCount64();
        if (!connected) {
            pulse::diagnostics::runtime::Event("picker_remote_host_connect_failed", {
                {"parent_pid", parent_pid}, {"error", connected.error}, {"connect_ms", t_connect - t0}});
            return static_cast<int>(connected.error);
        }
        // The cold host serves a single verified peer. Overlap driver startup
        // with the protocol handshake and appearance/configuration work.
        PickerHostGraphics graphics;
        PulsePickerUiV2ApiControlLimits extended{};
        if (FAILED(PulsePickerUiGetApiV2(PULSE_PICKER_UI_V2_VERSION, sizeof(extended), &extended.base)) ||
            extended.reserved || extended.max_control_items < PULSE_PICKER_UI_V2_LEGACY_CONTROL_ITEMS) return ERROR_NOT_SUPPORTED;
        return ServeConnectedSession(std::move(channel), parent_pid, extended.base,
                                     wire::PeerControlItemLimit(extended.max_control_items), t0);
    } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}

namespace {
int ServeWarmPicker(const std::wstring& override_pipe, HANDLE stop, bool embedded) {
    try {
        const auto self = OwnExePath();
        if (self.empty()) return 2;

        const bool isolated = !override_pipe.empty();
        const auto still_current = [&] { return isolated || IsCurrentWarmPickerHost(self); };

        if (!still_current()) return 0;

        // The main application already loaded the UI libraries and owns the
        // process-wide device prefetch. Only keep a thread-local device lease.
        std::optional<PickerHostGraphics> graphics;
        WarmDeviceLease warm_devices;
        if (!embedded) {
            graphics.emplace();
            for (const wchar_t* library : {L"d2d1.dll", L"dwrite.dll", L"d3d11.dll", L"dxgi.dll",
                                           L"dcomp.dll", L"windowscodecs.dll", L"uxtheme.dll"}) {
                LoadLibraryExW(library, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
            LoadLibraryExW((DirOf(self) + L"\\lumatext.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        }

        PulsePickerUiV2ApiControlLimits extended{};
        if (FAILED(PulsePickerUiGetApiV2(PULSE_PICKER_UI_V2_VERSION, sizeof(extended), &extended.base)) ||
            extended.reserved || extended.max_control_items < PULSE_PICKER_UI_V2_LEGACY_CONTROL_ITEMS) {
            return ERROR_NOT_SUPPORTED;
        }
        const uint32_t max_items = wire::PeerControlItemLimit(extended.max_control_items);

        warm_devices.Retain();
        pulse::ipc::picker::WarmRemoteServer server;
        // Start owns the only pipe instance (FILE_FLAG_FIRST_PIPE_INSTANCE).
        // A previous runtime can still be completing Save As after hand-off.
        // Retry on this STA without blocking startup or holding a second device.
        for (DWORD delay = 100;; delay = (std::min)(delay * 2, 5000ul)) {
            const auto started = server.Start(override_pipe);
            if (started) break;
            if (!embedded || (started.error != ERROR_ACCESS_DENIED && started.error != ERROR_PIPE_BUSY))
                return static_cast<int>(started.error);
            warm_devices.Reset();
            if (WaitForSingleObject(stop, delay) != WAIT_TIMEOUT || !still_current()) return 0;
        }

        pulse::diagnostics::runtime::Event("picker_warm_remote_host_listening", {
            {"isolated", isolated ? 1u : 0u}, {"embedded", embedded ? 1u : 0u}});

        for (;;) {
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) break;
            Channel channel;
            DWORD client_pid = 0;
            const auto accepted = server.AcceptNext(channel, client_pid, {stop, 60000});
            if (accepted.error == ERROR_CANCELLED) break;
            if (accepted.error == ERROR_TIMEOUT) {
                warm_devices.Reset();
                graphics.reset();
                if (!still_current()) break;
                continue;
            }
            if (!accepted) continue;
            const ULONGLONG t_session = GetTickCount64();
            ServeConnectedSession(std::move(channel), client_pid, extended.base, max_items, t_session, &warm_devices, stop);
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0 || !still_current()) break;
        }
        server.Stop();
        return ERROR_SUCCESS;
    } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
}

struct PickerStandby {
    PipeHandle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::mutex mutex;
    std::thread worker;

    ~PickerStandby() {
        if (worker.joinable()) {
            SetEvent(stop.Get());
            worker.join();
        }
    }
};

PickerStandby& Standby() {
    static PickerStandby standby;
    return standby;
}
}

void SeedPickerStandby(bool isolated_test) noexcept {
    try {
        std::wstring pipe;
        if (isolated_test) {
            wchar_t name[256]{};
            const DWORD n = GetEnvironmentVariableW(L"PULSE_WARM_REMOTE_PIPE_OVERRIDE", name, ARRAYSIZE(name));
            if (!n || n >= ARRAYSIZE(name) || !GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", nullptr, 0)) return;
            pipe.assign(name, n);
            if (!pipe.starts_with(L"\\\\.\\pipe\\PulseRealWarmE2E-")) return;
        } else if (!IsCurrentWarmPickerHost(OwnExePath())) {
            return;
        }
        auto& standby = Standby();
        std::lock_guard lock(standby.mutex);
        const HANDLE stop = standby.stop.Get();
        if (!stop || WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) return;
        if (standby.worker.joinable()) {
            if (WaitForSingleObject(standby.worker.native_handle(), 0) != WAIT_OBJECT_0) return;
            standby.worker.join();
        }
        standby.worker = std::thread([stop, pipe = std::move(pipe)] {
            if (FAILED(OleInitialize(nullptr))) return;
            pulse::picker_inprocess::UseApplicationLanguageForPickerThread();
            ServeWarmPicker(pipe, stop, true);
            OleUninitialize();
        });
    } catch (...) {
        // The provider can still start a one-shot host for an actual request.
    }
}

void RequestPickerStandbyStop() noexcept {
    if (const HANDLE stop = Standby().stop.Get()) SetEvent(stop);
}

bool PickerStandbyWindowVisible() noexcept {
    const HWND window = standby_window.load();
    DWORD pid = 0;
    return window && GetWindowThreadProcessId(window, &pid) && pid == GetCurrentProcessId() && IsWindowVisible(window);
}

void JoinPickerStandby() noexcept {
    RequestPickerStandbyStop();
    auto& standby = Standby();
    std::lock_guard lock(standby.mutex);
    if (!standby.worker.joinable()) return;
    HANDLE thread = standby.worker.native_handle();
    DWORD index = 0;
    CoWaitForMultipleHandles(0, INFINITE, 1, &thread, &index);
    standby.worker.join();
}

int RunPickerWarmRemoteHost(const std::wstring& override_pipe, const std::wstring& stop_event_name) {
    if (override_pipe.empty() || stop_event_name.empty()) return ERROR_INVALID_PARAMETER;
    PipeHandle stop(OpenEventW(SYNCHRONIZE, FALSE, stop_event_name.c_str()));
    if (!stop) return static_cast<int>(GetLastError());
    return ServeWarmPicker(override_pipe, stop.Get(), false);
}
}
