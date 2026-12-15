#include "picker_client.h"
#include "picker_session.h"
#include <optional>
#include "../common/picker_owner_guard.h"
#include <array>

#include <filesystem>
#include <thread>

namespace pulse::ipc::picker {
namespace {
Message Terminal(const Message& request, Status status, DWORD error = ERROR_SUCCESS) {
    Response response;
    if (const auto* body = std::get_if<Request>(&request.body)) response.operation = body->operation;
    response.status = status;
    response.error_code = error;
    response.error_source = error ? ErrorSource::Win32 : ErrorSource::None;
    return {request.request_id, std::move(response)};
}
struct ClientGuard {
    bool& active;
    explicit ClientGuard(bool& value) : active(value) { active = true; }
    ~ClientGuard() { active = false; }
};

struct Child {
    PipeHandle job;
    PipeHandle process;
    ~Child() {
        // Closing this private job cannot terminate the caller or unrelated apps.
        job.Reset();
        if (process) WaitForSingleObject(process.Get(), 5000);
    }
};
// A warm standby host, when one of this bundle listens. nullopt: none answered,
// and the caller starts a host the usual way. Once connected, negotiation or
// request failures are terminal; never retry a potentially delivered request.
std::optional<PickerClientOutcome> ExchangeStandby(const std::wstring& executable, const std::wstring& desktop, const Message& request, HWND owner, HANDLE cancel) {
    Channel channel;
    DWORD server_pid = 0;
    if (!ConnectStandby(executable, desktop, channel, server_pid, {cancel, 200})) return std::nullopt;
    Message sent = request;
    if (auto* body = std::get_if<Request>(&sent.body); body && owner) {
        body->required_capabilities |= CallerWindow;
        body->caller_window = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(owner));
    }
    AllowSetForegroundWindow(server_pid);
    const auto negotiated = NegotiatePickerSession(channel, sent, {cancel, 5000});
    if (!negotiated) return PickerClientOutcome{Terminal(request, negotiated.error == ERROR_CANCELLED ? Status::Cancelled : Status::Failed,
                                    negotiated.error == ERROR_CANCELLED ? ERROR_SUCCESS : negotiated.error), false, false};
    const auto delivered = channel.Send(sent, {cancel, 5000});
    if (!delivered) return PickerClientOutcome{Terminal(request, delivered.error == ERROR_CANCELLED ? Status::Cancelled : Status::Failed,
                                   delivered.error == ERROR_CANCELLED ? ERROR_SUCCESS : delivered.error), true, false};
    Message response;
    const auto received = channel.Receive(response, {cancel, INFINITE});
    // Leaving closes the pipe, which closes the standby's dialog on cancellation.
    if (!received) return PickerClientOutcome{Terminal(request, received.error == ERROR_CANCELLED ? Status::Cancelled : Status::Failed,
                                   received.error == ERROR_CANCELLED ? ERROR_SUCCESS : received.error), true, false};
    if (!ValidateResponse(sent, response)) return PickerClientOutcome{Terminal(request, Status::Failed, ERROR_INVALID_DATA), true, false};
    const auto* body = std::get_if<Response>(&response.body);
    const bool shown = body && (body->status == Status::Accepted || body->status == Status::Cancelled);
    return PickerClientOutcome{std::move(response), true, shown};
}
PickerClientOutcome Exchange(const std::wstring& executable, const std::wstring& desktop,
                             const Message& request, HWND owner, HANDLE cancel) {
    Server server;
    auto transport = Server::Create(server);
    if (!transport) return {Terminal(request, Status::Failed, transport.error), false, false};
    Child child;
    child.job.Reset(CreateJobObjectW(nullptr, nullptr));
    if (!child.job) return {Terminal(request, Status::Failed, GetLastError()), false, false};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(child.job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return {Terminal(request, Status::Failed, GetLastError()), false, false};
    std::wstring command = L"\"" + executable + L"\" --picker-host " + server.Name() + L" " +
        std::to_wstring(GetCurrentProcessId());
    // The host owns its dialog by this window (it verifies that the window is
    // ours and only observes it; our PickerOwnerGuard keeps the modality).
    if (owner) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(owner));
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.lpDesktop = const_cast<wchar_t*>(desktop.c_str());
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED,
                        nullptr, nullptr, &startup, &info))
        return {Terminal(request, Status::Failed, GetLastError()), false, false};
    child.process.Reset(info.hProcess);
    PipeHandle thread(info.hThread);
    if (!AssignProcessToJobObject(child.job.Get(), child.process.Get())) {
        const DWORD error = GetLastError();
        TerminateProcess(child.process.Get(), error); // Only our still-suspended child.
        return {Terminal(request, Status::Failed, error), false, false};
    }
    // Our caller is in the foreground; let the host's dialog take it over.
    AllowSetForegroundWindow(info.dwProcessId);
    if (ResumeThread(thread.Get()) == static_cast<DWORD>(-1))
        return {Terminal(request, Status::Failed, GetLastError()), false, false};
    Channel channel;
    bool request_delivered = false;
    transport = server.Accept(child.process.Get(), channel, {cancel, 10000});
    if (transport) transport = NegotiatePickerSession(channel, request, {cancel, 10000});
    if (transport) {
        request_delivered = true;
        transport = channel.Send(request, {cancel, 10000});
    }
    Message response;
    if (transport) transport = channel.Receive(response, {cancel, INFINITE});
    if (!transport) return {Terminal(request, transport.error == ERROR_CANCELLED ? Status::Cancelled : Status::Failed,
                                     transport.error == ERROR_CANCELLED ? ERROR_SUCCESS : transport.error), request_delivered, false};
    if (!ValidateResponse(request, response)) return {Terminal(request, Status::Failed, ERROR_INVALID_DATA), request_delivered, false};
    // No result reaches the caller until the private host is cleaned up.
    WaitForSingleObject(child.process.Get(), 2000);
    const auto* body = std::get_if<Response>(&response.body);
    const bool shown = body && (body->status == Status::Accepted || body->status == Status::Cancelled);
    return {std::move(response), request_delivered, shown};
}
}

PickerClientOutcome RunPickerClientDetailed(std::wstring executable, Message request, HWND owner, HANDLE cancel,
                                            bool lease_enabled_owner) {
    static thread_local bool active = false;
    if (active) return {Terminal(request, Status::Failed, ERROR_BUSY), false, false};
    ClientGuard call(active);
    std::vector<uint8_t> encoded;
    if (!std::holds_alternative<Request>(request.body) || Encode(request, encoded) != CodecError::None)
        return {Terminal(request, Status::Failed, ERROR_INVALID_DATA), false, false};
    if (owner && !IsWindow(owner))
        return {Terminal(request, Status::Failed, ERROR_INVALID_WINDOW_HANDLE), false, false};
    if (executable.find(L'"') != std::wstring::npos || !std::filesystem::path(executable).is_absolute())
        return {Terminal(request, Status::Failed, ERROR_INVALID_NAME), false, false};
    if (cancel) {
        const DWORD state = WaitForSingleObject(cancel, 0);
        if (state == WAIT_OBJECT_0) return {Terminal(request, Status::Cancelled), false, false};
        if (state != WAIT_TIMEOUT) return {Terminal(request, Status::Failed, ERROR_INVALID_HANDLE), false, false};
    }
    wchar_t desktop[32768]{};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desktop, sizeof(desktop), &needed))
        return {Terminal(request, Status::Failed, GetLastError()), false, false};
    PipeHandle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    PipeHandle done(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop || !done) return {Terminal(request, Status::Failed, GetLastError()), false, false};
    PickerClientOutcome outcome{Terminal(request, Status::Failed, ERROR_GEN_FAILURE), false, false};
    pulse::PickerOwnerGuard modality(owner, lease_enabled_owner ? executable.c_str() : nullptr);
    if (modality.Error()) return {Terminal(request, Status::Failed, modality.Error()), false, false};
    if (!modality.Alive()) return {Terminal(request, Status::Cancelled), false, false};
    std::thread worker;
    try {
        worker = std::thread([&] {
            try { auto warm = ExchangeStandby(executable, desktop, request, owner, stop.Get());
                outcome = warm ? std::move(*warm) : Exchange(executable, desktop, request, owner, stop.Get()); }
            catch (...) {
                // Exchange may have thrown after sending, before assigning outcome.
                outcome = {Terminal(request, Status::Failed, ERROR_NOT_ENOUGH_MEMORY), true, false};
            }
            SetEvent(done.Get());
        });
    } catch (const std::system_error&) { return {Terminal(request, Status::Failed, ERROR_NOT_ENOUGH_MEMORY), false, false}; }
    bool quit = false;
    int quit_code = 0;
    DWORD pump_error = ERROR_SUCCESS;
    bool cancelling = false;
    for (;;) {
        if (quit) {
            WaitForSingleObject(done.Get(), INFINITE); // Worker cleanup never requires caller UI dispatch.
            break;
        }
        HANDLE handles[3]{done.Get(), nullptr, nullptr};
        DWORD count = 1;
        DWORD cancel_index = 0, pre_hide_index = 0;
        if (cancel && !cancelling) { cancel_index = count; handles[count++] = cancel; }
        if (HANDLE pre_hide = modality.PreHideEvent()) { pre_hide_index = count; handles[count++] = pre_hide; }
        const DWORD wait = MsgWaitForMultipleObjectsEx(count, handles, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_FAILED) { pump_error = GetLastError(); SetEvent(stop.Get()); cancelling = true; }
        if (pre_hide_index && wait == WAIT_OBJECT_0 + pre_hide_index) {
            modality.CompletePreHideRestore();
            continue;
        }
        if ((cancel_index && wait == WAIT_OBJECT_0 + cancel_index) || !modality.Alive()) {
            SetEvent(stop.Get()); cancelling = true;
        }
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit = true; quit_code = static_cast<int>(message.wParam);
                SetEvent(stop.Get()); cancelling = true;
                break;
            } else {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (HANDLE pre_hide = modality.PreHideEvent(); pre_hide && WaitForSingleObject(pre_hide, 0) == WAIT_OBJECT_0) {
                modality.CompletePreHideRestore();
            }
            if (WaitForSingleObject(done.Get(), 0) == WAIT_OBJECT_0) break;
        }
    }
    worker.join();
    // done may race cancellation, owner destruction or an already queued quit.
    MSG pending_quit{};
    if (!quit && PeekMessageW(&pending_quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {
        quit = true;
        quit_code = static_cast<int>(pending_quit.wParam);
    }
    if (quit) PostQuitMessage(quit_code);
    if (pump_error) return {Terminal(request, Status::Failed, pump_error), outcome.request_delivered, outcome.ui_shown};
    if (cancelling || quit || !modality.Alive() ||
        (cancel && WaitForSingleObject(cancel, 0) == WAIT_OBJECT_0))
        return {Terminal(request, Status::Cancelled), outcome.request_delivered, outcome.ui_shown};
    return outcome;
}

Message RunPickerClient(std::wstring executable, Message request, HWND owner, HANDLE cancel) {
    return RunPickerClientDetailed(std::move(executable), std::move(request), owner, cancel).response;
}
} // namespace pulse::ipc::picker
