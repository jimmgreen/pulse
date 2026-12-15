// Pulse setup bootstrapper: wizard (setup_ui) or silent install engine.
//
// The process starts unelevated (asInvoker). A machine install relaunches
// itself elevated and waits. The installer asks the interactive desktop to
// restart Pulse, so neither a low-integrity parent nor the admin token leaks
// into the GUI (--restore-update-session after /PULSEUPDATE=1).

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <filesystem>
#include <string>

#include "setup_common.h"
#include "setup_engine.h"
#include "setup_log.h"
#include "setup_options.h"
#include "setup_payload.h"
#include "setup_registry.h"
#include "setup_strings.h"
#include "setup_ui.h"
#include "setup_uninstall.h"
#include "setup_desktop_launch.h"
#include "setup_dialog_bridge.h"
#include "setup_dialog_pack_pins.h"
#include "setup_dialog_versions.h"
#include "../common/dialog_admin_auto_task.h"
#include "../common/dialog_admin_trust.h"
#include "../common/dialog_bridge_paths.h"
#include "../common/os_version.h"

using namespace pulse::setup;

namespace {

std::wstring SelfPath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n == 0) return {};
        if (n < path.size()) { path.resize(n); return path; }
        path.resize(path.size() * 2);
    }
}

std::wstring TempPath() {
    wchar_t buffer[MAX_PATH + 1];
    const DWORD n = GetTempPathW(MAX_PATH + 1, buffer);
    std::wstring p(buffer, n);
    while (!p.empty() && p.back() == L'\\') p.pop_back();
    return p;
}

std::wstring DefaultLogPath() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf_s(name, L"\\Pulse-Setup-%04u%02u%02u-%02u%02u%02u.log", t.wYear, t.wMonth, t.wDay, t.wHour,
               t.wMinute, t.wSecond);
    return TempPath() + name;
}

// One appended log for the periodic retry instead of a new file per run.
std::wstring CleanupLogPath() {
    const std::wstring path = TempPath() + L"\\Pulse-Setup-VersionCleanup.log";
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) &&
        (data.nFileSizeHigh || data.nFileSizeLow > 1024 * 1024)) DeleteFileW(path.c_str());
    return path;
}

// {app}\uninstall.exe /CLEANUPVERSIONS, started by the elevated dialog helper.
// Only its own installation, never an elevation prompt or any UI.
int RunVersionCleanup(const Options& o, const std::wstring& self) {
    const std::wstring app = ParentDir(self);
    if (!IsPulseInstallDir(app)) { Log(L"Not a Pulse installation: " + app); return kExitPrepareFailed; }
    if (!o.test && !IsProcessElevated()) { Log(L"Deferred version cleanup requires elevation"); return kExitCancelledBefore; }
    const int code = pulse::setup::RunDeferredVersionCleanup(app);
    Log(L"Exit code " + std::to_wstring(code));
    return code;
}

void ShowError(const Options& o, const std::wstring& text) {
    if (o.very_silent || o.suppress_msgboxes) return;
    MessageBoxW(nullptr, text.c_str(), Text(DetectLanguage(o.lang.c_str()), Str::WindowTitle), MB_OK | MB_ICONERROR);
}

void LaunchPulse(const std::wstring& app, const wchar_t* args) {
    const std::wstring exe = app + L"\\pulse.exe";
    const HRESULT result = LaunchFromDesktop(exe, args, app);
    if (SUCCEEDED(result)) {
        Log(L"Requested desktop-user launch: " + Quote(exe) + L" " + args);
    } else {
        Log(L"Desktop-user launch failed: " + std::to_wstring(static_cast<unsigned long>(result)));
    }
}

// Runs this setup elevated with the same arguments and returns its exit code.
int RunElevated(const Options& o, const std::wstring& self, std::wstring& app_dir, bool& launch) {
    const std::wstring result_file = TempPath() + L"\\Pulse-Setup-" + std::to_wstring(GetCurrentProcessId()) + L".result";
    DeleteFileW(result_file.c_str());
    std::wstring args = o.raw + L" /PULSE-ELEVATED /LOG=" + Quote(LogPath()) + L" /RESULTFILE=" + Quote(result_file);
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD e = GetLastError();
        Log(L"Elevation failed: " + Win32Error(e));
        return e == ERROR_CANCELLED ? kExitCancelledBefore : kExitPrepareFailed;
    }
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD code = kExitPrepareFailed;
    GetExitCodeProcess(sei.hProcess, &code);
    CloseHandle(sei.hProcess);
    std::string data;
    if (ReadWholeFile(result_file, data)) {
        // "<app dir>\n<launch|>"
        const auto nl = data.find('\n');
        app_dir = Utf8ToWide(data.substr(0, nl));
        launch = nl != std::string::npos && data.compare(nl + 1, 6, "launch") == 0;
    }
    DeleteFileW(result_file.c_str());
    return static_cast<int>(code);
}

int RunUninstaller(const Options& o, const std::wstring& self) {
    const Lang lang = DetectLanguage(o.lang.c_str());
    UninstallRequest request;
    request.options = o;
    const size_t slash = self.find_last_of(L'\\');
    const std::wstring self_name = slash == std::wstring::npos ? self : self.substr(slash + 1);
    if (!o.dir.empty()) {
        request.app_dir = NormalizeDir(o.dir);
    } else if (EqualsNoCase(self_name, L"uninstall.exe") || IsPulseInstallDir(ParentDir(self))) {
        request.app_dir = ParentDir(self);
    } else if (const auto previous = FindPreviousInstall(o.test ? kTestUninstallKey : kUninstallKey)) {
        request.app_dir = NormalizeDir(previous->dir);
    } else {
        request.app_dir = ParentDir(self);
    }
    // InitializeUninstall: silent removal (the upgrade path) keeps user data.
    request.cleanup_data = !o.silent;
    if (!IsPulseInstallDir(request.app_dir)) {
        Log(L"Not a Pulse installation: " + request.app_dir);
        ShowError(o, L"Pulse was not found in " + request.app_dir + L".");
        return kExitPrepareFailed;
    }
    if (!o.test && !IsProcessElevated() && !o.elevated_child) {
        Options elevated_opts = o;
        if (o.dir.empty() && !SameDirectory(ParentDir(self), request.app_dir)) {
            if (!elevated_opts.raw.empty()) elevated_opts.raw += L' ';
            elevated_opts.raw += L"/DIR=" + Quote(request.app_dir);
        }
        std::wstring unused;
        bool launch = false;
        const int code = RunElevated(elevated_opts, self, unused, launch);
        Log(L"Elevated uninstaller exited with " + std::to_wstring(code));
        return code;
    }
    // Keep {app} free of our working directory so it can be removed.
    SetCurrentDirectoryW(TempPath().c_str());
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int code = kExitOk;
    bool self_delete = false;
    if (!o.silent) {
        const WizardOutcome w = RunUninstallWizard(self, request, lang);
        code = w.exit_code;
        self_delete = w.self_delete && code == kExitOk;
    } else {
        const UninstallResult r = RunUninstall(request, {});
        code = r.exit_code;
        self_delete = r.schedule_self_delete && code == kExitOk;
        if (code != kExitOk) ShowError(o, r.error);
        else if (r.restore_result > 0 && !o.suppress_msgboxes && !o.very_silent)
            MessageBoxW(nullptr, Text(lang, r.restore_result == 1 ? Str::IntegrationIncomplete : Str::IntegrationFailed),
                        L"Pulse", MB_OK | MB_ICONWARNING);
    }
    CoUninitialize();
    if (self_delete) {
        if (SameDirectory(ParentDir(self), request.app_dir)) {
            ScheduleSelfDelete(self, request.app_dir);
        } else {
            const std::wstring installed_uninstaller = request.app_dir + L"\\uninstall.exe";
            SetFileAttributesW(installed_uninstaller.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(installed_uninstaller.c_str())) {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND)
                    MoveFileExW(installed_uninstaller.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            }
            RemoveDirectoryW(request.app_dir.c_str());
        }
    }
    Log(L"Exit code " + std::to_wstring(code));
    return code;
}

// The kernel's build, not RtlGetVersion's: a compatibility layer on this file
// (属性 > 兼容性, or one inherited through __COMPAT_LAYER) made Windows 11 24H2
// report an old build and the Windows 10 gate refuse it. Unknown = no gate.
DWORD WindowsBuild() {
    const uint32_t reported = pulse::os::ReportedWindowsBuild();
    const uint32_t build = pulse::os::TrueWindowsBuild();
    if (reported != build) {
        wchar_t layer[512]{};
        const DWORD n = GetEnvironmentVariableW(L"__COMPAT_LAYER", layer, ARRAYSIZE(layer));
        Log(L"Compatibility layer: reported build " + std::to_wstring(reported) + L", real build " +
            std::to_wstring(build) + L", __COMPAT_LAYER=" + (n > 0 && n < ARRAYSIZE(layer) ? layer : L"(none)"));
    }
    return build ? build : 0xFFFFFFFF;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    const Options o = ParseOptions(GetCommandLineW());
    LogOpen(o.log.empty() ? (o.cleanup_versions ? CleanupLogPath() : DefaultLogPath()) : o.log);
    Log(L"Pulse setup: " + o.raw);
    const std::wstring self = SelfPath();

    // UI fixtures use an empty payload and never enter installation or uninstall dispatch.
    if (o.test && GetEnvironmentVariableW(L"PULSE_SETUP_UI_PROBE", nullptr, 0) != 0) {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(com)) return kExitPrepareFailed;
        Payload fixture_payload;
        InstallRequest fixture;
        fixture.options = o;
        fixture.app_dir = o.dir.empty() ? ParentDir(self) + L"\\probe-app" : o.dir;
        fixture.index_path = fixture.app_dir + L"\\index";
        const WizardOutcome outcome = RunWizard(fixture_payload, self, fixture, DetectLanguage(o.lang.c_str()));
        CoUninitialize();
        return outcome.exit_code;
    }

    // {app}\uninstall.exe is this bootstrapper without a payload.
    const size_t slash = self.find_last_of(L'\\');
    const std::wstring self_name = slash == std::wstring::npos ? self : self.substr(slash + 1);
    if (o.cleanup_versions) {
        if (!EqualsNoCase(self_name, L"uninstall.exe")) return kExitPrepareFailed;
        return RunVersionCleanup(o, self);
    }
    if (o.provision_dialog_bridge || o.disable_dialog_bridge) {
        if (!o.test && !IsProcessElevated()) {
            if (o.elevated_child) return kExitCancelledBefore;
            std::wstring unused_dir;
            bool unused_launch = false;
            return RunElevated(o, self, unused_dir, unused_launch);
        }
        const std::wstring app = !o.dir.empty() ? NormalizeDir(ExpandEnv(o.dir)) : ParentDir(self);
        const bool valid_app = IsPulseInstallDir(app) || FileExists(app + L"\\pulse.exe");
        if (!valid_app) {
            Log(L"Dialog bridge maintenance rejected invalid app dir: " + app);
            return kExitPrepareFailed;
        }
        // Pulse waits two minutes for this run; give up on the lock well before that.
        const DialogBridgeMaintenanceLock maintenance_lock(60000);
        if (maintenance_lock.error != ERROR_SUCCESS) {
            Log(L"Dialog bridge maintenance is busy in another run: err=" + std::to_wstring(maintenance_lock.error));
            return kExitPrepareFailed;
        }
        if (o.disable_dialog_bridge) {
            if (SUCCEEDED(pulse::dialog_admin_auto::ValidateInstalledRoot(app, false))) {
                pulse::dialog_admin_auto::Remove(app);
            }
            // The broker and Common Files binaries are shared by every user of this
            // machine. The caller has already turned their own takeover off; keep the
            // bridge while another signed-in user still has it on.
            if (AnyUserDialogTakeoverEnabled()) {
                Log(L"DisableAndRemoveDialogBridge skipped: another signed-in user still uses Pulse dialogs");
                return kExitOk;
            }
            const DWORD err = DisableAndRemoveDialogBridge(app);
            Log(L"DisableAndRemoveDialogBridge: err=" + std::to_wstring(err));
            return err == ERROR_SUCCESS ? kExitOk : kExitFailed;
        }
        // Everything the LocalSystem broker will load must come from places only
        // administrators can write. The install tree supplies the host, the explorer
        // bridge and the FindSourceFile fallbacks, so it has to be protected itself;
        // a folder that merely contains a pulse.exe is not enough.
        if (!o.test) {
            const DWORD protected_app = pulse::dialog_admin::VerifyProtectedPath(app, true);
            if (protected_app != ERROR_SUCCESS) {
                Log(L"ProvisionDialogBridge refused an app dir users can modify: " + app +
                    L" err=" + std::to_wstring(protected_app));
                return kExitPrepareFailed;
            }
        }
        // The hashes come from this binary, never from the command line: whoever can
        // rewrite the stage directory under %LOCALAPPDATA% can also start this program
        // with arguments of their choosing.
        const std::wstring pins = CompiledDialogPackPins();
        if (pins.empty() || o.stage_dir.empty()) {
            Log(L"ProvisionDialogBridge has no compiled dialog pack catalog or stage dir");
            return kExitPrepareFailed;
        }
        // Copy the pinned files out of the user-writable stage first and verify the
        // copies: hashing the source would leave a window to swap a file before it
        // is staged. Only the copy is read from here on.
        const std::wstring bridge_root = pulse::dialog_bridge_paths::CommonDialogBridgeRoot();
        if (bridge_root.empty()) return kExitPrepareFailed;
        const std::wstring incoming = std::filesystem::path(bridge_root).parent_path().wstring() +
            L"\\DialogBridgeIncoming\\" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(GetTickCount64());
        const DWORD copied = CopyPinnedDialogPack(o.stage_dir, incoming, pins, !o.test);
        if (copied != ERROR_SUCCESS) {
            Log(L"ProvisionDialogBridge staged pack failed verification: err=" + std::to_wstring(copied));
            return kExitPrepareFailed;
        }
        struct IncomingCleanup {
            std::wstring dir;
            ~IncomingCleanup() {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
                // Drop the shared parent once no other sweep is using it.
                RemoveDirectoryW(std::filesystem::path(dir).parent_path().c_str());
            }
        } cleanup{incoming};
        const auto pack_file = [&](const wchar_t* name) {
            const std::wstring path = incoming + L"\\" + name;
            return FileExists(path) ? path : std::wstring{};
        };

        BridgeStageRequest req{};
        req.app_dir = app;
        req.stage_source_dir = incoming;
        const std::wstring runtime_pulse = InstalledRuntimeFile(app, L"pulse.exe");
        req.host_exe = !runtime_pulse.empty() ? runtime_pulse : (app + L"\\pulse.exe");
        req.core_source_x64 = pack_file(pulse::dialog_bridge_paths::kCoreDllName64);
        const std::wstring runtime_helper = InstalledRuntimeFile(app, L"pulse_explorer_bridge.exe");
        if (!runtime_helper.empty() && FileExists(runtime_helper)) {
            req.explorer_bridge_source_x64 = runtime_helper;
        }
        // 32-bit processes: present when the pack was built with the x86 companion.
        req.core_source_x86 = pack_file(pulse::dialog_bridge_paths::kCoreDllName32);
        if (!req.core_source_x86.empty()) req.explorer_bridge_source_x86 = pack_file(L"pulse_explorer_bridge32.exe");
        req.harden_dacl = !o.test;
        req.configure_service = !o.test;
        req.start_service = !o.test;
        req.register_hklm_com = false;
        const BridgeStageResult res = ProvisionDialogBridge(req);
        // Lets a later upgrade tell this opt-in apart from bridges that older
        // installers staged for everyone, even when this user is not signed in then.
        if (res.error == ERROR_SUCCESS && !o.test) {
            const DWORD marker = WriteDialogBridgeOptInMarker();
            if (marker != ERROR_SUCCESS) Log(L"Dialog bridge opt-in marker: err=" + std::to_wstring(marker));
        }
        Log(L"On-demand ProvisionDialogBridge: err=" + std::to_wstring(res.error) +
            L" gen=" + std::to_wstring(res.generation) +
            L" x86=" + std::to_wstring(res.core32_staged ? 1 : 0) +
            L" running=" + std::to_wstring(res.service_running ? 1 : 0) + DescribeBridgeProvisionSteps(res));
        return res.error == ERROR_SUCCESS ? kExitOk : kExitFatalInstall;
    }
    if (o.uninstall || EqualsNoCase(self_name, L"uninstall.exe")) return RunUninstaller(o, self);

    Payload payload;
    std::wstring error;
    const Lang lang = DetectLanguage(o.lang.c_str());
    if (!payload.Open(self, error)) {
        Log(L"Payload: " + error);
        ShowError(o, DescribeInstallError(lang, o.pulse_update, kExitPrepareFailed, InstallIssue::Package, error)
            .Message(lang, LogPath()));
        return kExitPrepareFailed;
    }
    // Same gate as [Setup] MinVersion in PulseSetup.iss (10.0 / 6.3).
    const DWORD build = WindowsBuild();
    if (payload.Info().min_windows_build && build < payload.Info().min_windows_build) {
        Log(L"Windows build " + std::to_wstring(build) + L" < required " + std::to_wstring(payload.Info().min_windows_build));
        ShowError(o, Text(lang, payload.Info().min_windows_build >= 10240 ? Str::ErrorWindows10 : Str::ErrorWindows81));
        return kExitPrepareFailed;
    }

    const bool needs_elevation = !o.test && !IsProcessElevated();
    if (needs_elevation && !o.elevated_child) {
        std::wstring app_dir;
        bool launch = false;
        const int code = RunElevated(o, self, app_dir, launch);
        Log(L"Elevated setup exited with " + std::to_wstring(code));
        // The installer child asks the desktop to launch. This parent may itself
        // be low-integrity (for example a downloaded installer opened by a host).
        return code;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const InstallRequest request = ResolveDefaults(o);
    InstallResult result;
    bool launch = false;
    if (!o.silent) {
        // The wizard reports its own errors.
        const WizardOutcome w = RunWizard(payload, self, request, lang);
        result.exit_code = w.exit_code;
        result.app_dir = w.app_dir;
        launch = w.launch;
        if (launch && o.test) { Log(L"Test install: not starting Pulse"); launch = false; }
    } else {
        result = RunInstall(payload, self, request, {});
        if (result.exit_code != kExitOk && result.exit_code != kExitCancelledBefore && result.exit_code != kExitCancelledDuring)
            ShowError(o, DescribeInstallError(lang, request.upgrade || o.pulse_update, result.exit_code, result.issue,
                result.error).Message(lang, LogPath()));
    }
    if (!o.result_file.empty() && result.exit_code == kExitOk) {
        const std::string data = WideToUtf8(result.app_dir) + (launch ? "\nlaunch" : "\n");
        WriteWholeFile(o.result_file, data.data(), data.size());
    }
    // Use the desktop token from the installer child as well as direct installs.
    // Never start the GUI with either a low-integrity parent or the admin token.
    if (!o.test && result.exit_code == kExitOk) {
        if (o.pulse_update) LaunchPulse(result.app_dir, L"--restore-update-session");
        else if (launch) LaunchPulse(result.app_dir, L"");
    }
    CoUninitialize();
    Log(L"Exit code " + std::to_wstring(result.exit_code));
    return result.exit_code;
}
