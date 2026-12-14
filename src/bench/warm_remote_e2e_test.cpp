#include "../common/dialog_bridge_paths.h"
#include "../app/app_messages.h"
#include "../ipc/picker_transport.h"
#include "../shell_bridge/dialog_core_abi.h"
#include "../shell_bridge/file_dialog_remote_provider.h"

#include <windows.h>
#include <tlhelp32.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace paths = pulse::dialog_bridge_paths;
namespace shell = pulse::shell_bridge;
using Microsoft::WRL::ComPtr;

namespace {
struct TempDir {
    fs::path dir;
    ~TempDir() {
        std::error_code ec;
        if (!dir.empty()) fs::remove_all(dir, ec);
    }
};

HRESULT ExerciseV2HandshakeAndValidate(const std::shared_ptr<const shell::FileDialogInprocessProvider>& provider,
                                       const std::wstring& valid_folder,
                                       const char* tag) {
    PulsePickerUiV2Initialize init{};
    init.size = sizeof(init);
    init.version = PULSE_PICKER_UI_V2_VERSION;
    PulsePickerUiV2Session session = 0;
    const HRESULT init_hr = provider->api.Initialize(&init, &session);
    if (FAILED(init_hr)) {
        std::printf("[DIAG] %s Initialize failed: 0x%08lX\n", tag, static_cast<unsigned long>(init_hr));
        return init_hr;
    }

    PulsePickerUiV2Config cfg{};
    cfg.size = sizeof(cfg);
    cfg.version = PULSE_PICKER_UI_V2_VERSION;
    cfg.required_capabilities = 0;
    cfg.access_policy = PULSE_PICKER_UI_V2_ACCESS_LOCAL_OPEN_V1;
    cfg.open_options = PULSE_PICKER_UI_V2_OPEN_ALLOW_MULTI_SELECT | PULSE_PICKER_UI_V2_OPEN_USE_DEFAULT_EXTENSION;
    cfg.native_options = 0x20001A40u;
    cfg.initial_folder = {valid_folder.c_str(), static_cast<uint32_t>(valid_folder.size())};
    HRESULT val_hr = provider->api.ValidateConfig(session, &cfg);
    if (SUCCEEDED(val_hr)) {
        const std::wstring autocad_path = L"D:\\work\\projects\\2026\\floor-plan-v2-sample.dwg";
        cfg.filename = {autocad_path.c_str(), static_cast<uint32_t>(autocad_path.size())};
        val_hr = provider->api.ValidateConfig(session, &cfg);
    }
    const HRESULT shut_hr = provider->api.Shutdown(session);
    if (FAILED(val_hr) || FAILED(shut_hr)) {
        std::printf("[DIAG] %s ValidateConfig=0x%08lX Shutdown=0x%08lX\n",
                    tag, static_cast<unsigned long>(val_hr), static_cast<unsigned long>(shut_hr));
    }
    return SUCCEEDED(val_hr) ? shut_hr : val_hr;
}

enum class PickerAction { Open, Cancel, SaveDuringExit };

bool NoChildPulse(DWORD pid) {
    pulse::ipc::picker::PipeHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!snapshot || !Process32FirstW(snapshot.Get(), &entry)) return false;
    do {
        if (entry.th32ParentProcessID == pid && _wcsicmp(entry.szExeFile, L"pulse.exe") == 0) return false;
    } while (Process32NextW(snapshot.Get(), &entry));
    return GetLastError() == ERROR_NO_MORE_FILES;
}

HWND TestMainWindow(DWORD pid) {
    HWND window = nullptr;
    while ((window = FindWindowExW(nullptr, window, L"PulseMainWindow", nullptr)) != nullptr) {
        DWORD owner = 0;
        if (GetWindowThreadProcessId(window, &owner) && owner == pid) return window;
    }
    return nullptr;
}

struct EmbeddedDialog {
    HWND main;
    PickerAction action;
    bool ready = false, survived = false;
    static HRESULT WINAPI OnEvent(void* context, const PulsePickerUiV2Event* event) {
        if (event->kind != PULSE_PICKER_UI_V2_EVENT_READY) return S_OK;
        auto& self = *static_cast<EmbeddedDialog*>(context);
        DWORD main_pid = 0, picker_pid = 0;
        const DWORD main_thread = GetWindowThreadProcessId(self.main, &main_pid);
        const DWORD picker_thread = GetWindowThreadProcessId(event->window, &picker_pid);
        self.ready = IsWindowVisible(event->window) && picker_pid == main_pid && picker_thread != main_thread &&
                     NoChildPulse(main_pid);
        if (self.action == PickerAction::SaveDuringExit) {
            if (!PostMessageW(self.main, pulse::WM_EXIT_PULSE, 0, 0)) return E_FAIL;
            const auto until = GetTickCount64() + 3000;
            while (IsWindow(self.main) && GetTickCount64() < until) Sleep(10);
            Sleep(2400); // Cross the application's normal two-second exit watchdog.
            self.survived = !IsWindow(self.main) && IsWindowVisible(event->window);
        }
        if (self.action == PickerAction::Cancel)
            return PostMessageW(event->window, WM_CLOSE, 0, 0) ? S_OK : E_FAIL;
        const HWND edit = GetDlgItem(event->window, 102);
        return edit && PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0) ? S_OK : E_FAIL;
    }
};

bool ExerciseEmbeddedDialog(const std::wstring& exe, DWORD pid, HWND main, const fs::path& directory,
                            PickerAction action) {
    const bool save = action == PickerAction::SaveDuringExit;
    const std::wstring folder = directory.wstring();
    const std::wstring name = save ? L"save-after-exit.txt" : L"open.txt";
    std::shared_ptr<const shell::FileDialogInprocessProvider> provider;
    shell::RemoteProviderTimings timings{};
    if (FAILED(shell::LoadFileDialogRemoteProvider(exe, provider, true, &timings)) ||
        !timings.warm_connected || timings.spawn_ms || timings.host_pid != pid) return false;
    const auto& api = provider->api;
    PulsePickerUiV2Initialize init{};
    init.size = sizeof(init);
    init.version = PULSE_PICKER_UI_V2_VERSION;
    PulsePickerUiV2Session session{};
    if (FAILED(api.Initialize(&init, &session))) return false;
    PulsePickerUiV2Config config{};
    config.size = sizeof(config);
    config.version = PULSE_PICKER_UI_V2_VERSION;
    config.access_policy = save ? PULSE_PICKER_UI_V2_ACCESS_LOCAL_SAVE_V1 : PULSE_PICKER_UI_V2_ACCESS_LOCAL_OPEN_V1;
    if (save) config.save_options = PULSE_PICKER_UI_V2_SAVE_OVERWRITE_PROMPT;
    config.initial_folder = {folder.data(), static_cast<uint32_t>(folder.size())};
    config.filename = {name.data(), static_cast<uint32_t>(name.size())};
    EmbeddedDialog dialog{main, action};
    PulsePickerUiV2Callbacks callbacks{};
    callbacks.size = sizeof(callbacks);
    callbacks.context = &dialog;
    callbacks.callback = EmbeddedDialog::OnEvent;
    std::vector<wchar_t> path(PULSE_PICKER_UI_V2_MAX_UNITS + 1);
    PulsePickerUiV2Result result{};
    result.size = sizeof(result);
    result.path = {path.data(), static_cast<uint32_t>(path.size()), 0};
    HRESULT hr = api.ValidateConfig(session, &config);
    if (SUCCEEDED(hr)) hr = api.Show(session, &config, &callbacks, &result);
    const HRESULT shutdown = api.Shutdown(session);
    std::printf("[INFO] embedded pid=%lu spawn=%llums ready=%d show=0x%08lX status=%u survived_exit=%d\n",
                pid, static_cast<unsigned long long>(timings.spawn_ms), dialog.ready, static_cast<unsigned long>(hr),
                result.status, dialog.survived);
    if (!dialog.ready || FAILED(shutdown)) return false;
    if (action == PickerAction::Cancel)
        return hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) && result.status == PULSE_PICKER_UI_V2_CANCELLED && !result.path.units;
    return hr == S_OK && result.status == PULSE_PICKER_UI_V2_ACCEPTED && fs::path(path.data()) == directory / name &&
           (!save || (dialog.survived && !fs::exists(directory / name)));
}

int CheckEmbedded(const std::wstring& exe, bool interactive, bool idle_only) {
    const auto suffix = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
    std::wstring desktop_name = L"PulsePickerEmbedded-" + suffix;
    const auto previous = GetThreadDesktop(GetCurrentThreadId());
    const auto desktop = interactive ? nullptr : CreateDesktopW(desktop_name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!interactive && (!desktop || !SetThreadDesktop(desktop))) return 2;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    wchar_t temp[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, temp)) return 2;
    const fs::path directory = fs::path(temp) / desktop_name;
    if (!fs::create_directory(directory)) return 2;
    TempDir fixture{directory};
    HANDLE file = CreateFileW((fixture.dir / L"open.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 2;
    CloseHandle(file);
    SetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", fixture.dir.c_str());
    SetEnvironmentVariableW(L"PULSE_DISABLE_WARM_REMOTE", nullptr);
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        std::fflush(stdout);
        if (!ok) ++failures;
    };
    enum class Scenario { Dialogs, Idle, Handoff, UnreadRedirect };
    for (const auto scenario : {Scenario::Dialogs, Scenario::Idle, Scenario::Handoff, Scenario::UnreadRedirect}) {
        if (idle_only && scenario == Scenario::Dialogs) continue;
        if (interactive && scenario != Scenario::Dialogs) continue;
        const std::wstring pipe = L"\\\\.\\pipe\\PulseRealWarmE2E-" + suffix + L"-" +
                                  std::to_wstring(static_cast<int>(scenario));
        SetEnvironmentVariableW(L"PULSE_WARM_REMOTE_PIPE_OVERRIDE", pipe.c_str());
        pulse::ipc::picker::WarmRemoteServer previous_host;
        if (scenario == Scenario::Handoff)
            check(static_cast<bool>(previous_host.Start(pipe)), "previous instance still owns the picker pipe");
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.lpDesktop = interactive ? nullptr : desktop_name.data();
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe + L"\" --test-instance \"" + fixture.dir.wstring() + L"\"";
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &si, &pi)) return 2;
        std::thread watchdog([process = pi.hProcess] {
            if (WaitForSingleObject(process, 25000) == WAIT_TIMEOUT) TerminateProcess(process, 99);
        });
        const auto deadline = GetTickCount64() + 10000;
        if (scenario == Scenario::Handoff) {
            while (!TestMainWindow(pi.dwProcessId) && GetTickCount64() < deadline) Sleep(25);
            Sleep(1500);
            previous_host.Stop();
        }
        while (!WaitNamedPipeW(pipe.c_str(), 20) && GetTickCount64() < deadline &&
               WaitForSingleObject(pi.hProcess, 25) == WAIT_TIMEOUT) {}
        HWND main = TestMainWindow(pi.dwProcessId);
        DWORD main_pid = 0;
        GetWindowThreadProcessId(main, &main_pid);
        check(main && main_pid == pi.dwProcessId && WaitNamedPipeW(pipe.c_str(), 50) && NoChildPulse(main_pid),
              "isolated main window hosts the picker endpoint without another pulse.exe");
        std::shared_ptr<const shell::FileDialogInprocessProvider> held;
        pulse::ipc::picker::PipeHandle unread;
        if (main && main_pid == pi.dwProcessId) {
            if (scenario == Scenario::UnreadRedirect) {
                unread.Reset(CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
                DWORD pending = 0;
                while (unread && PeekNamedPipe(unread.Get(), nullptr, 0, nullptr, &pending, nullptr) &&
                       !pending && GetTickCount64() < deadline) Sleep(10);
                check(pending > 0, "caller leaves the redirect unread");
                PostMessageW(main, pulse::WM_EXIT_PULSE, 0, 0);
            } else if (scenario != Scenario::Dialogs) {
                shell::RemoteProviderTimings timings{};
                check(SUCCEEDED(shell::LoadFileDialogRemoteProvider(exe, held, true, &timings)) &&
                      timings.warm_connected && timings.host_pid == main_pid && NoChildPulse(main_pid),
                      scenario == Scenario::Handoff ? "new main PID takes over after previous instance releases pipe"
                                                    : "idle caller connected to main PID");
                PostMessageW(main, pulse::WM_EXIT_PULSE, 0, 0);
            } else {
                check(ExerciseEmbeddedDialog(exe, main_pid, main, fixture.dir, PickerAction::Open),
                      "Open returns exact path from a separate STA in the main PID");
                check(ExerciseEmbeddedDialog(exe, main_pid, main, fixture.dir, PickerAction::Cancel),
                      "cancel reuses the main PID and returns no path");
                check(ExerciseEmbeddedDialog(exe, main_pid, main, fixture.dir, PickerAction::SaveDuringExit),
                      "Save As survives application exit and delivers the exact result");
            }
        }
        DWORD code = 1;
        const bool exited = WaitForSingleObject(pi.hProcess, 1500) == WAIT_OBJECT_0 &&
                            GetExitCodeProcess(pi.hProcess, &code) && code == 0;
        check(exited, scenario == Scenario::Dialogs ? "exit completes after Save As"
                                                   : "exit disconnects an idle client without the watchdog");
        if (!exited) TerminateProcess(pi.hProcess, 98);
        watchdog.join();
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CoUninitialize();
    if (desktop) check(SetThreadDesktop(previous) && CloseDesktop(desktop), "release private test desktop");
    return failures ? 1 : 0;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && wcscmp(argv[2], L"--embedded-idle") == 0) return CheckEmbedded(argv[1], false, true);
    if (argc >= 3 && wcscmp(argv[2], L"--embedded-only") == 0) {
        // The visible READY event requires DWM composition on the input desktop.
        const bool interactive = argc == 4 && wcscmp(argv[3], L"--interactive") == 0;
        return CheckEmbedded(argv[1], interactive, false);
    }
    const bool host_only = argc == 3 && wcscmp(argv[2], L"--host-only") == 0;
    if (!host_only && argc < 4) {
        std::printf("[FAIL] usage: %ls <pulse.exe> (--embedded-only [--interactive] | --embedded-idle | --host-only | <PulseDialogStub64.dll> <PulseDialogCore64.dll>)\n", argv[0]);
        return 2;
    }

    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };

    check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "CoInitializeEx STA");

    const std::wstring pulse_exe = argv[1];
    const std::wstring stub_src = argv[2];
    const std::wstring core_src = host_only ? L"" : argv[3];

    wchar_t temp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, temp);
    TempDir fixture;
    fixture.dir = fs::path(temp) / (L"pulse-e2e-" + std::to_wstring(GetCurrentProcessId()) +
                                    L"-" + std::to_wstring(GetTickCount64()));
    fs::create_directories(fixture.dir);

    // =========================================================================
    // Part A: REAL pulse.exe Cold Spawn vs REAL pulse.exe Persistent Warm Host
    // =========================================================================
    {
        // 1. Cold baseline: force cold CreateProcessW(pulse.exe --picker-remote-host).
        SetEnvironmentVariableW(L"PULSE_DISABLE_WARM_REMOTE", L"1");
        SetEnvironmentVariableW(L"PULSE_WARM_REMOTE_PIPE_OVERRIDE", nullptr);

        shell::RemoteProviderTimings cold_timings{};
        std::shared_ptr<const shell::FileDialogInprocessProvider> cold_provider;
        const HRESULT cold_load = shell::LoadFileDialogRemoteProvider(pulse_exe, cold_provider, true, &cold_timings);
        const HRESULT cold_val = (SUCCEEDED(cold_load) && cold_provider)
            ? ExerciseV2HandshakeAndValidate(cold_provider, fixture.dir.wstring(), "COLD") : E_FAIL;
        cold_provider.reset();

        std::printf("[INFO] REAL pulse.exe COLD: hr=0x%08lX spawn=%llums accept=%llums hello=%llums total=%llums pid=%u\n",
                    static_cast<unsigned long>(cold_load),
                    static_cast<unsigned long long>(cold_timings.spawn_ms),
                    static_cast<unsigned long long>(cold_timings.accept_ms),
                    static_cast<unsigned long long>(cold_timings.hello_ms),
                    static_cast<unsigned long long>(cold_timings.total_ms),
                    cold_timings.host_pid);
        check(SUCCEEDED(cold_load) && SUCCEEDED(cold_val) && !cold_timings.warm_connected,
              "REAL pulse.exe cold --picker-remote-host completed Hello + Initialize + ValidateConfig + Shutdown");

        // 2. Spawn REAL pulse.exe --picker-warm-remote-host on an isolated test pipe.
        const std::wstring suffix = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        const std::wstring test_pipe = L"\\\\.\\pipe\\PulseRealWarmE2E-" + suffix;
        // A listener that accepts the connection but never sends a redirect
        // must not add a separate two-second read timeout before cold launch.
        {
            namespace ipc = pulse::ipc::picker;
            ipc::WarmRemoteServer stalled;
            const auto name = test_pipe + L"-stalled";
            check(static_cast<bool>(stalled.Start(name)), "created unresponsive warm listener");
            ipc::Channel unused;
            DWORD pid = 0;
            const auto start = GetTickCount64();
            const auto result = ipc::ConnectWarmRemote(pulse_exe, {}, unused, pid, {nullptr, 80}, name);
            check(!result && result.error == ERROR_TIMEOUT && !pid && GetTickCount64() - start < 500,
                  "stalled warm redirect respects the connection budget");
            // A client can time out and close before the host calls ConnectNamedPipe.
            // The next accept must wait normally instead of spinning on ERROR_NO_DATA.
            stalled.AcceptNext(unused, pid, {nullptr, 50});
            const auto retry = stalled.AcceptNext(unused, pid, {nullptr, 50});
            check(!retry && retry.error == ERROR_TIMEOUT,
                  "abandoned warm redirect leaves the listener reusable");
        }
        const std::wstring stop_name = L"Local\\PulseRealWarmStop-" + suffix;
        HANDLE stop_evt = CreateEventW(nullptr, TRUE, FALSE, stop_name.c_str());
        check(stop_evt != nullptr, "created stop event for real warm pulse.exe");

        std::wstring cmd = L"\"" + pulse_exe + L"\" --picker-warm-remote-host " + test_pipe + L" " + stop_name;
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL started = CreateProcessW(pulse_exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        check(started != FALSE, "launched real pulse.exe --picker-warm-remote-host");

        if (started) {
            // Wait up to 8s for warm host to finish pre-warming D2D/LumaText and start listening.
            bool pipe_ready = false;
            for (int i = 0; i < 160; ++i) {
                if (WaitNamedPipeW(test_pipe.c_str(), 50) || GetLastError() == ERROR_SEM_TIMEOUT) {
                    pipe_ready = true;
                    break;
                }
                if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) break;
                Sleep(50);
            }
            check(pipe_ready, "real warm pulse.exe pre-warmed and opened persistent V2 pipe");

            SetEnvironmentVariableW(L"PULSE_DISABLE_WARM_REMOTE", nullptr);
            SetEnvironmentVariableW(L"PULSE_WARM_REMOTE_PIPE_OVERRIDE", test_pipe.c_str());

            uint64_t warm_total_sum = 0;
            bool all_warm_ok = true;
            for (int iter = 0; iter < 3; ++iter) {
                shell::RemoteProviderTimings wt{};
                std::shared_ptr<const shell::FileDialogInprocessProvider> wp;
                const HRESULT hr_load = shell::LoadFileDialogRemoteProvider(pulse_exe, wp, true, &wt);
                if (iter == 0 && wp && wt.warm_connected) {
                    namespace ipc = pulse::ipc::picker;
                    ipc::Channel other;
                    DWORD other_pid = 0;
                    const auto start = GetTickCount64();
                    const auto busy = ipc::ConnectWarmRemote(pulse_exe, {}, other, other_pid,
                                                              {nullptr, 1000}, test_pipe);
                    check(!busy && busy.error == ERROR_TIMEOUT && !other_pid && GetTickCount64() - start < 500,
                          "busy warm host yields promptly without interrupting the first client");
                }
                const HRESULT hr_val = (SUCCEEDED(hr_load) && wp)
                    ? ExerciseV2HandshakeAndValidate(wp, fixture.dir.wstring(), "WARM") : E_FAIL;
                wp.reset();
                std::printf("[INFO] REAL pulse.exe WARM #%d: hr=0x%08lX warm=%d spawn=%llums accept=%llums hello=%llums total=%llums pid=%u\n",
                            iter + 1, static_cast<unsigned long>(hr_load), wt.warm_connected ? 1 : 0,
                            static_cast<unsigned long long>(wt.spawn_ms),
                            static_cast<unsigned long long>(wt.accept_ms),
                            static_cast<unsigned long long>(wt.hello_ms),
                            static_cast<unsigned long long>(wt.total_ms),
                            wt.host_pid);
                if (FAILED(hr_load) || FAILED(hr_val) || !wt.warm_connected || wt.spawn_ms != 0 || wt.host_pid != pi.dwProcessId) {
                    all_warm_ok = false;
                }
                warm_total_sum += wt.total_ms;
            }
            const double warm_avg_ms = static_cast<double>(warm_total_sum) / 3.0;
            std::printf("[INFO] REAL pulse.exe E2E summary: cold=%llums vs warm_avg=%.2fms (3 sequential sessions on 1 process PID=%lu)\n",
                        static_cast<unsigned long long>(cold_timings.total_ms), warm_avg_ms, pi.dwProcessId);
            check(all_warm_ok, "3 sequential V2 sessions reused single warm pulse.exe with spawn_ms=0");
            check(warm_avg_ms < static_cast<double>(cold_timings.total_ms),
                  "REAL warm pulse.exe total handshake latency is strictly faster than cold spawn");

            SetEvent(stop_evt);
            const bool clean_exit = WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0;
            DWORD exit_code = 999;
            GetExitCodeProcess(pi.hProcess, &exit_code);
            if (!clean_exit) TerminateProcess(pi.hProcess, 1);
            check(clean_exit && exit_code == 0, "real warm pulse.exe shut down cleanly on stop event");
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }

        SetEnvironmentVariableW(L"PULSE_WARM_REMOTE_PIPE_OVERRIDE", nullptr);
        if (stop_evt) CloseHandle(stop_evt);
    }

    if (host_only) {
        CoUninitialize();
        return failures ? 1 : 0;
    }

    // =========================================================================
    // Part B: REAL PulseDialogStub64.dll -> REAL PulseDialogCore64.dll E2E
    // =========================================================================
    {
        const fs::path bridge_root = fixture.dir / L"RealBridge";
        const fs::path core_dir = bridge_root / L"v" / L"realcore";
        fs::create_directories(core_dir);
        fs::copy_file(stub_src, bridge_root / paths::kStubDllName64, fs::copy_options::overwrite_existing);
        fs::copy_file(core_src, core_dir / paths::kCoreDllName64, fs::copy_options::overwrite_existing);

        paths::ActiveBridgePointer ptr{};
        ptr.schema = 1;
        ptr.generation = 1;
        ptr.core_dir_x64 = core_dir.wstring();
        ptr.host_exe = pulse_exe;
        ptr.install_root = fs::path(pulse_exe).parent_path().wstring();
        check(paths::WriteActiveBridgePointer(bridge_root.wstring(), ptr) == ERROR_SUCCESS,
              "staged real PulseDialogStub64.dll + real PulseDialogCore64.dll + active-bridge.json");

        HMODULE h_comdlg = LoadLibraryW(L"comdlg32.dll");
        HMODULE stub = LoadLibraryW((bridge_root / paths::kStubDllName64).c_str());
        check(stub != nullptr, "LoadLibraryW(real PulseDialogStub64.dll) succeeds");
        if (stub) {
            using ActivateFn = DWORD (WINAPI*)(uint32_t);
            using StatusFn = HRESULT (WINAPI*)(PulseStubStatusV1*);
            using GcoFn = HRESULT (WINAPI*)(REFCLSID, REFIID, void**);
            auto p_activate = reinterpret_cast<ActivateFn>(GetProcAddress(stub, "PulseStubActivate"));
            auto p_status = reinterpret_cast<StatusFn>(GetProcAddress(stub, "PulseStubGetStatus"));
            auto p_gco = reinterpret_cast<GcoFn>(GetProcAddress(stub, "DllGetClassObject"));
            check(p_activate && p_status && p_gco, "resolved real Stub exports");

            const DWORD act_err = p_activate(PULSE_STUB_FLAG_INSTALL_SINK_HOOKS | PULSE_STUB_FLAG_DIRECT_REVEAL);
            PulseStubStatusV1 st{};
            st.size = sizeof(st);
            const HRESULT st_hr = p_status(&st);
            std::printf("[INFO] Real Stub->Core status: act_err=%lu loaded=%u gen=%llu build_id=%llu hook_mask=0x%X\n",
                        act_err, st.core_loaded, static_cast<unsigned long long>(st.generation),
                        static_cast<unsigned long long>(st.core_build_id), st.active_hook_mask);
            check(act_err == ERROR_SUCCESS && SUCCEEDED(st_hr) &&
                      st.core_loaded == 1 && st.generation == 1 &&
                      st.core_build_id >= 52 && st.active_hook_mask != 0,
                  "real PulseDialogStub64.dll loaded real PulseDialogCore64.dll and installed live sink hooks");

            // Create real wrapped IFileOpenDialog + IFileSaveDialog via Stub -> Core -> native comdlg32 (zero recursion!).
            ComPtr<IClassFactory> open_factory, save_factory;
            ComPtr<IFileOpenDialog> open_dlg;
            ComPtr<IFileSaveDialog> save_dlg;
            const HRESULT hr_of = p_gco(CLSID_FileOpenDialog, IID_PPV_ARGS(&open_factory));
            const HRESULT hr_od = SUCCEEDED(hr_of) && open_factory ? open_factory->CreateInstance(nullptr, IID_PPV_ARGS(&open_dlg)) : E_FAIL;
            const HRESULT hr_sf = p_gco(CLSID_FileSaveDialog, IID_PPV_ARGS(&save_factory));
            const HRESULT hr_sd = SUCCEEDED(hr_sf) && save_factory ? save_factory->CreateInstance(nullptr, IID_PPV_ARGS(&save_dlg)) : E_FAIL;
            FILEOPENDIALOGOPTIONS opts = 0;
            check(SUCCEEDED(hr_of) && SUCCEEDED(hr_od) && open_dlg && SUCCEEDED(open_dlg->GetOptions(&opts)),
                  "real Stub -> Core DllGetClassObject creates working wrapped IFileOpenDialog with zero recursion");
            check(SUCCEEDED(hr_sf) && SUCCEEDED(hr_sd) && save_dlg && SUCCEEDED(save_dlg->GetOptions(&opts)),
                  "real Stub -> Core DllGetClassObject creates working wrapped IFileSaveDialog with zero recursion");
        }
        if (h_comdlg) FreeLibrary(h_comdlg);
    }

    CoUninitialize();
    return failures ? 1 : 0;
}
