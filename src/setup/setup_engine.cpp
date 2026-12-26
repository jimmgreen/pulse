#include "setup_engine.h"
#include "setup_install_handoff.h"
#include "setup_dialog_migration.h"
#include "setup_dialog_bridge.h"
#include "setup_dialog_versions.h"
#include "setup_runtime_transaction.h"
#include "setup_dialog_admin_task_transaction.h"
#include "start_pin_registration.h"

#include "setup_common.h"
#include "setup_log.h"
#include "setup_process.h"
#include "setup_registry.h"
#include "setup_service.h"
#include "setup_shortcut.h"
#include "setup_transaction.h"
#include "setup_uninstall.h"

#include "../common/dialog_auto_repair.h"
#include "../common/dialog_bridge_paths.h"
#include "../common/json_utils.h"
#include "../common/utf8_file.h"

#include <windows.h>
#include <knownfolders.h>
#include "../common/legacy_delivery_maintenance.h"
#include "setup_desktop_launch.h"

#include <optional>
#include <algorithm>

namespace pulse::setup {
namespace {

constexpr wchar_t kUninstallerName[] = L"uninstall.exe";
constexpr wchar_t kWinEVerbKey[] =
    L"Software\\Classes\\CLSID\\{52205fd8-5dfb-447d-801a-d0b52f2e83e1}\\shell\\opennewwindow\\command";
constexpr wchar_t kThisPcCommandKey[] =
    L"Software\\Classes\\CLSID\\{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\shell\\open\\command";
constexpr wchar_t kRecycleBinCommandKey[] =
    L"Software\\Classes\\CLSID\\{645FF040-5081-101B-9F08-00AA002F954E}\\shell\\open\\command";

}  // namespace

bool FileExists(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

namespace {

const wchar_t* UninstallKey(const Options& o) { return o.test ? kTestUninstallKey : kUninstallKey; }

bool ExplorerHelperMachine(const std::wstring& file, WORD machine) {
    const HANDLE input = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (input == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos{};
    DWORD read = 0, signature = 0;
    IMAGE_FILE_HEADER header{};
    bool valid = ReadFile(input, &dos, sizeof(dos), &read, nullptr) && read == sizeof(dos) &&
        dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew >= static_cast<LONG>(sizeof(dos)) && dos.e_lfanew <= 64 * 1024 * 1024;
    LARGE_INTEGER offset{}; offset.QuadPart = dos.e_lfanew;
    valid = valid && SetFilePointerEx(input, offset, nullptr, FILE_BEGIN) &&
        ReadFile(input, &signature, sizeof(signature), &read, nullptr) && read == sizeof(signature) &&
        signature == IMAGE_NT_SIGNATURE && ReadFile(input, &header, sizeof(header), &read, nullptr) &&
        read == sizeof(header) && header.Machine == machine &&
        (header.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) && !(header.Characteristics & IMAGE_FILE_DLL);
    CloseHandle(input);
    return valid;
}

// ---- ConfiguredIndexPath ---------------------------------------------------

std::optional<std::wstring> ReadExplicitIndexPath(const Options& options = {}) {
    if (!options.test) {
        const std::wstring base = KnownFolder(FOLDERID_ProgramData) + L"\\Pulse";
        std::wstring config = base + L"\\index-config.json";
        if (!FileExists(config)) config = base + L"\\Index\\config.json";
        std::wstring json;
        if (pulse::ReadUtf8File(config, json)) {
            const auto path = NormalizeDir(pulse::json::ExtractString(json, L"index_path"));
            if (!path.empty()) return path;
        }
    }
    const auto previous = FindPreviousInstall(UninstallKey(options));
    if (previous) {
        if (previous->index_path) {
            const auto path = NormalizeDir(*previous->index_path);
            if (!path.empty()) return path;
        }
        const std::wstring local_index = NormalizeDir(previous->dir + L"\\Index");
        if (DirectoryHasPulseIndexArtifacts(local_index)) return local_index;
    }
    return std::nullopt;
}

}  // namespace

std::wstring ConfiguredIndexPath() {
    if (const auto path = ReadExplicitIndexPath()) return *path;
    return NormalizeDir(KnownFolder(FOLDERID_ProgramData) + L"\\Pulse\\Index");
}

namespace {

// ---- Shell-integration preservation when the install directory moves ------

struct UpgradePrefs {
    bool captured = false;
    std::wstring previous_exe;
    std::optional<std::wstring> startup;
    bool directory = false, drive = false, win_e = false, this_pc = false, recycle_bin = false, directory_explore = false;

    std::wstring Flags() const {
        std::wstring p;
        if (directory) p += L" --directory";
        else if (directory_explore) p += L" --directory-explore";
        if (drive) p += L" --drive";
        if (win_e) p += L" --win-e";
        if (this_pc) p += L" --this-pc";
        if (recycle_bin) p += L" --recycle-bin";
        return p;
    }
};

bool CommandTargetsExe(std::wstring command, const std::wstring& exe) {
    while (!command.empty() && (command.front() == L' ' || command.front() == L'\t')) command.erase(0, 1);
    if (command.empty()) return false;
    std::wstring token;
    if (command[0] == L'"') {
        const auto end = command.find(L'"', 1);
        if (end == std::wstring::npos) return false;
        token = command.substr(1, end - 1);
    } else {
        token = command.substr(0, command.find_first_of(L" \t"));
    }
    return CompareStringOrdinal(token.c_str(), -1, exe.c_str(), -1, TRUE) == CSTR_EQUAL;
}

UpgradePrefs CaptureUpgradePrefs(const std::wstring& previous_exe) {
    UpgradePrefs p;
    p.captured = true;
    p.previous_exe = previous_exe;
    p.startup = ReadString(HKEY_CURRENT_USER, 0, kRunKey, L"Pulse");
    auto targets = [&](const wchar_t* key) {
        auto c = ReadString(HKEY_CURRENT_USER, 0, key, L"");
        return c && CommandTargetsExe(*c, previous_exe);
    };
    p.directory = targets(L"Software\\Classes\\Directory\\shell\\open\\command");
    p.directory_explore = targets(L"Software\\Classes\\Directory\\shell\\explore\\command");
    p.drive = targets(L"Software\\Classes\\Drive\\shell\\open\\command");
    p.win_e = targets(kWinEVerbKey);
    p.this_pc = targets(kThisPcCommandKey);
    p.recycle_bin = targets(kRecycleBinCommandKey);
    return p;
}

std::wstring ReplaceExe(std::wstring command, const std::wstring& old_exe, const std::wstring& new_exe) {
    std::wstring lower = command, lower_old = old_exe;
    CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
    CharLowerBuffW(lower_old.data(), static_cast<DWORD>(lower_old.size()));
    const auto pos = lower.find(lower_old);
    if (pos != std::wstring::npos) command.replace(pos, old_exe.size(), new_exe);
    return command;
}

bool RestoreUpgradePrefs(const UpgradePrefs& p, const std::wstring& app, std::wstring& error) {
    if (!p.captured) return true;
    const std::wstring exe = app + L"\\pulse.exe";
    const auto flags = p.Flags();
    if (flags.empty()) return true;
    const auto r = RunProcess(InstalledRuntimeFile(app, L"pulse_integration.exe"),
                              flags.substr(1) + L" --upgrade-from " + Quote(p.previous_exe) + L" --exe " + Quote(exe),
                              true);
    if (!r.started || r.exit_code != 0) {
        error = L"Shell integration migration failed (" + std::to_wstring(r.exit_code) +
            L"). Both installation directories were kept; the previous version was not removed.";
        Log(error);
        return false;
    }
    const auto migrated = CaptureUpgradePrefs(exe);
    if ((p.directory && !migrated.directory) || (p.drive && !migrated.drive) ||
        (p.win_e && !migrated.win_e) || (p.this_pc && !migrated.this_pc) ||
        (p.recycle_bin && !migrated.recycle_bin)) {
        error = L"Cannot verify migrated shell commands. Both installation directories were kept; the previous version was not removed.";
        Log(error);
        return false;
    }
    return true;
}

// Splits a registered UninstallString into exe and arguments.
bool SplitCommandLine(const std::wstring& command, std::wstring& exe, std::wstring& args) {
    std::wstring c = command;
    while (!c.empty() && c.front() == L' ') c.erase(0, 1);
    if (c.empty()) return false;
    if (c[0] == L'"') {
        const auto end = c.find(L'"', 1);
        if (end == std::wstring::npos) return false;
        exe = c.substr(1, end - 1);
        args = c.substr(end + 1);
    } else {
        const auto sp = c.find(L' ');
        exe = c.substr(0, sp);
        args = sp == std::wstring::npos ? L"" : c.substr(sp + 1);
    }
    return !exe.empty();
}

// ---- Misc ------------------------------------------------------------------

bool WriteUninstaller(const std::wstring& self, uint64_t stub_size, const std::wstring& dest, std::wstring& error) {
    // The uninstaller is this bootstrapper without the payload.
    HANDLE in = CreateFileW(self.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (in == INVALID_HANDLE_VALUE) { error = L"Cannot read setup image: " + Win32Error(GetLastError()); return false; }
    std::string image(static_cast<size_t>(stub_size), '\0');
    DWORD read = 0;
    const bool ok = ReadFile(in, image.data(), static_cast<DWORD>(image.size()), &read, nullptr) && read == image.size();
    CloseHandle(in);
    if (!ok) { error = L"Cannot read setup image"; return false; }
    if (!WriteWholeFile(dest, image.data(), image.size())) {
        error = L"Cannot write " + dest + L": " + Win32Error(GetLastError());
        return false;
    }
    return true;
}

// Staged files are flushed once before the commit so that a power loss after
// the journal is removed cannot leave truncated executables behind.
bool FlushTree(const std::wstring& root, const std::vector<std::wstring>& files, std::wstring& error) {
    for (const auto& rel : files) {
        const std::wstring p = root + L"\\" + rel;
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE || !FlushFileBuffers(h)) {
            error = L"Cannot flush " + p + L": " + Win32Error(GetLastError());
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            return false;
        }
        CloseHandle(h);
    }
    return true;
}

// Inno's uninstaller files of a taken-over installation (unins000.exe/.dat/.msg).
void RemoveInnoUninstaller(const std::wstring& app) {
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((app + L"\\unins???.*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        std::wstring name = fd.cFileName;
        const auto dot = name.rfind(L'.');
        if (dot == std::wstring::npos) continue;
        const std::wstring ext = name.substr(dot);
        if (!EqualsNoCase(ext, L".exe") && !EqualsNoCase(ext, L".dat") && !EqualsNoCase(ext, L".msg")) continue;
        const std::wstring path = app + L"\\" + name;
        if (!DeleteFileW(path.c_str())) MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        Log(L"Removed Inno uninstaller file " + name);
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

struct Ctx {
    const InstallRequest& req;
    const EngineCallbacks& cb;
    void Phase(Phase p, const std::wstring& s) const {
        Log(s);
        if (cb.phase) cb.phase(p, s);
    }
};

InstallResult Fail(int code, std::wstring error, InstallIssue issue = InstallIssue::General) {
    Log(L"FAILED (" + std::to_wstring(code) + L"): " + error);
    InstallResult r;
    r.exit_code = code;
    r.issue = issue;
    r.error = std::move(error);
    return r;
}

}  // namespace

InstallRequest ResolveDefaults(const Options& options) {
    InstallRequest r;
    r.options = options;
    const auto previous = FindPreviousInstall(UninstallKey(options));
    if (!options.dir.empty()) {
        r.app_dir = NormalizeDir(ExpandEnv(options.dir));
    } else if (previous && FileExists(previous->dir + L"\\pulse.exe")) {
        r.app_dir = previous->dir;
        Log(L"Reusing registered Pulse directory: " + r.app_dir);
    } else {
        r.app_dir = KnownFolder(FOLDERID_ProgramFiles) + (options.test ? L"\\Pulse Test" : L"\\Pulse");
    }
    if (previous && FileExists(previous->dir + L"\\pulse.exe")) {
        r.upgrade = true;
        r.previous_version = ReadString(previous->where.root, previous->where.view, UninstallKey(options),
                                        L"DisplayVersion").value_or(L"");
    }
    if (previous && previous->tasks) r.tasks = *previous->tasks;  // UsePreviousTasks
    if (options.tasks) ApplyTaskList(*options.tasks, r.tasks, true);
    if (options.merge_tasks) ApplyTaskList(*options.merge_tasks, r.tasks, false);
    if (options.test) r.tasks.index_service = r.tasks.startup = false;
    if (!options.index_path.empty()) {
        r.index_path = NormalizeIndexSelection(ExpandEnv(options.index_path), r.app_dir, {}, false);
        r.index_explicit = true;
    } else if (options.test) {
        r.index_path = DefaultIndexPathForApp(r.app_dir, true);
        r.index_explicit = false;
    } else if (const auto configured = ReadExplicitIndexPath(options)) {
        r.index_path = *configured;
        r.index_explicit = true;
    } else {
        r.index_path = DefaultIndexPathForApp(r.app_dir, false);
        r.index_explicit = false;
    }
    return r;
}

InstallResult RunInstall(Payload& payload, const std::wstring& self_path, const InstallRequest& req,
                         const EngineCallbacks& cb) {
    const Ctx ctx{req, cb};
    const Options& o = req.options;
    const std::wstring app = NormalizeDir(req.app_dir);
    const bool real = !o.test;
    const std::wstring prior_index_path = real ? ConfiguredIndexPath() : std::wstring();
    const std::wstring raw_index = req.index_path.empty() ? DefaultIndexPathForApp(app, o.test) : req.index_path;
    const std::wstring target_index_path = NormalizeIndexSelection(raw_index, app, prior_index_path, false);
    ctx.Phase(Phase::Preparing, L"Installing Pulse " + std::wstring(payload.Info().version.begin(),
                                                                       payload.Info().version.end()) +
                                    L" to " + app + (o.test ? L" (test mode)" : L""));
    Log(L"Tasks: " + FormatTaskList(req.tasks) + L"; index path: " + target_index_path);
    if (app.size() < 4 || app[1] != L':') return Fail(kExitPrepareFailed, L"Invalid installation directory: " + app, InstallIssue::Location);

    const auto previous = FindPreviousInstall(UninstallKey(o));
    const bool in_place = previous && SameDirectory(previous->dir, app) && FileExists(previous->dir + L"\\pulse.exe");
    if (previous) Log(L"Previous install: " + previous->dir + (previous->inno ? L" (Inno)" : L"") +
                      (in_place ? L", upgrading in place" : L""));

    if (previous && real && NestedInstallDirectories(previous->dir, app))
        return Fail(kExitPrepareFailed, L"The old and new installation directories must not contain each other. Choose a separate directory.", InstallIssue::Location);

    // An unattended update may only replace the registered machine install in place.
    if (o.pulse_update && (!in_place || (real && !previous->where.machine())))
        return Fail(kExitPrepareFailed, L"Pulse update requires the existing installation directory and scope.", InstallIssue::Scope);

    // 1. Extract and verify everything before any running Pulse is disturbed.
    CreateDirs(app);
    // Held until return: the dialog helper's deferred cleanup must not see a
    // published version before its pointer names it.
    VersionLock version_lock;
    if (const DWORD locked = version_lock.Acquire(app, 120000)) {
        if (locked == ERROR_SHARING_VIOLATION)
            return Fail(kExitPrepareFailed, L"Another Pulse maintenance task is still running. Try again in a few minutes.", InstallIssue::Maintenance);
        Log(L"Version lock unavailable; continuing: " + Win32Error(locked));
    }
    DialogLayoutMigration migration(app, real);
    RuntimeRegistrationTransaction runtime_registration(app, real);
    DialogAdminTaskTransaction admin_task(app, real);
    FileTransaction tx(app, [&](std::wstring& failure) { return migration.Recover(failure) && runtime_registration.Recover(failure) && admin_task.Recover(failure); });
    std::wstring error;
    if (!tx.Begin(error)) return Fail(kExitPrepareFailed, error, InstallIssue::Write);
    ctx.Phase(Phase::Extracting, L"Extracting files");
    const ULONGLONG t0 = GetTickCount64();
    bool cancelled = false;
    const ProgressCallback progress = [&](const ExtractProgress& p) {
        if (cb.progress && !cb.progress(p)) { cancelled = true; return false; }
        return true;
    };
    if (!payload.ExtractTo(tx.StagingDir(), progress, error)) {
        tx.Abort();
        if (cancelled) return Fail(kExitCancelledDuring, L"Cancelled.");
        return Fail(kExitPrepareFailed, L"Extraction failed: " + error, InstallIssue::Extract);
    }
    std::vector<std::wstring> files;
    uint64_t total_bytes = 0;
    for (const auto& f : payload.Info().files) { files.push_back(f.path); total_bytes += f.size; }
    if (!WriteUninstaller(self_path, payload.Info().payload_offset, tx.StagingDir() + L"\\" + kUninstallerName,
                          error)) {
        tx.Abort();
        return Fail(kExitPrepareFailed, error, InstallIssue::Write);
    }
    files.push_back(kUninstallerName);
    total_bytes += payload.Info().payload_offset;
    const std::string defaults = SetupDefaultsIni(req.tasks, req.ui);
    const std::wstring defaults_source = (previous ? previous->dir : app) + L"\\setup-defaults.ini";
    const std::wstring defaults_staged = tx.StagingDir() + L"\\setup-defaults.ini";
    const bool defaults_written = FileExists(defaults_source)
        ? CopyFileW(defaults_source.c_str(), defaults_staged.c_str(), FALSE) != FALSE
        : WriteWholeFile(defaults_staged, defaults.data(), defaults.size());
    if (!defaults_written) { tx.Abort(); return Fail(kExitPrepareFailed, L"Cannot write setup defaults", InstallIssue::Write); }
    files.push_back(L"setup-defaults.ini");
    DialogVersionPlan dialog_version;
    if (!PrepareDialogVersion(app, tx.StagingDir(), files, dialog_version, error)) { tx.Abort(); return Fail(kExitPrepareFailed, error, InstallIssue::Version); }
    const auto supplied = [&](const std::wstring& relative) {
        return std::any_of(files.begin(), files.end(), [&](auto file) {
            std::replace(file.begin(), file.end(), L'/', L'\\');
            return EqualsNoCase(file, relative.c_str());
        });
    };
    const std::wstring helper_relative = dialog_version.app_runtime.relative_directory + L"\\pulse_explorer_bridge.exe";
    const bool has_bridge_stage = std::any_of(files.begin(), files.end(), IsDialogBridgeStageFile);
    const bool has_app_helper = dialog_version.app_runtime.versioned && supplied(helper_relative);
    const bool strict_bridge_payload = has_bridge_stage && has_app_helper;
    const bool helper32_payload = supplied(L"DialogBridgeStage\\pulse_explorer_bridge32.exe");
    const bool core32_payload = supplied(L"DialogBridgeStage\\PulseDialogCore32.dll");
    const bool main_helper64 = dialog_version.app_runtime.machine == IMAGE_FILE_MACHINE_AMD64;
    if (has_app_helper && !ExplorerHelperMachine(tx.StagingDir() + L"\\" + helper_relative,
            static_cast<WORD>(dialog_version.app_runtime.machine))) {
        tx.Abort(); return Fail(kExitPrepareFailed, L"Explorer bridge helper architecture does not match application payload.", InstallIssue::Package);
    }
    if (helper32_payload && (!strict_bridge_payload || !main_helper64)) {
        tx.Abort(); return Fail(kExitPrepareFailed, L"Explorer bridge sidecar has no matching x64 application payload.", InstallIssue::Package);
    }
    if (strict_bridge_payload) {
        const auto core = main_helper64 ? L"DialogBridgeStage\\PulseDialogCore64.dll" : L"DialogBridgeStage\\PulseDialogCore32.dll";
        const auto stub = main_helper64 ? L"DialogBridgeStage\\PulseDialogStub64.dll" : L"DialogBridgeStage\\PulseDialogStub32.dll";
        const bool supported_machine = main_helper64 || dialog_version.app_runtime.machine == IMAGE_FILE_MACHINE_I386;
        if (!supported_machine || !supplied(core) || !supplied(stub) || !supplied(L"DialogBridgeStage\\PulseDialogBroker.exe") ||
            (core32_payload && (!supplied(L"DialogBridgeStage\\PulseDialogStub32.dll") ||
                !supplied(L"DialogBridgeStage\\PulseDialogInject32.exe"))) ||
            !ExplorerHelperMachine(tx.StagingDir() + L"\\" + helper_relative,
                static_cast<WORD>(dialog_version.app_runtime.machine)) ||
            (main_helper64 && core32_payload && !helper32_payload) ||
            (helper32_payload && (!core32_payload || !ExplorerHelperMachine(
                tx.StagingDir() + L"\\DialogBridgeStage\\pulse_explorer_bridge32.exe", IMAGE_FILE_MACHINE_I386)))) {
            tx.Abort(); return Fail(kExitPrepareFailed, L"Explorer bridge payload is incomplete or has mismatched architectures.", InstallIssue::Package);
        }
    }
    if (dialog_version.versioned) migration.SetVersionDirectory(dialog_version.relative_directory);
    for(const auto& companion : dialog_version.companions)
        migration.SetCompanionVersionDirectory(dialog_auto::Architecture::X86,companion.relative_directory);
    std::vector<std::wstring> manifest_files;
    manifest_files.reserve(files.size());
    for (const auto& f : files) {
        if (!IsDialogBridgeStageFile(f)) manifest_files.push_back(f);
    }
    if (!WriteFileManifest(tx.StagingDir(), manifest_files)) { tx.Abort(); return Fail(kExitPrepareFailed, L"Cannot stage installed-file list.", InstallIssue::Write); }
    files.push_back(kFileManifestName);
    if (dialog_version.versioned || dialog_version.app_runtime.versioned)
        dialog_version.replacements.insert(dialog_version.replacements.end() - 1, kFileManifestName);
    else dialog_version.replacements.push_back(kFileManifestName);
    if (!FlushTree(tx.StagingDir(), files, error)) { tx.Abort(); return Fail(kExitPrepareFailed, error, InstallIssue::Write); }
    Log(L"Extracted and flushed " + std::to_wstring(files.size()) + L" files in " +
        std::to_wstring(GetTickCount64() - t0) + L" ms");

    if (!PublishDialogVersion(app, tx.StagingDir(), dialog_version, error)) { tx.Abort(); return Fail(kExitPrepareFailed, error, InstallIssue::Version); }

    if (!runtime_registration.Prepare(error)) { tx.Abort(); return Fail(kExitPrepareFailed, error); }
    // 2. Close Pulse and its hosts (PrepareToInstall).
    std::vector<std::wstring> dirs{app};
    if (previous && !SameDirectory(previous->dir, app)) dirs.push_back(previous->dir);
    ctx.Phase(Phase::Closing, L"Closing Pulse");
    McpUpdateGuard mcp_update;
    auto* const mcp_guard = in_place ? &mcp_update : nullptr;
    auto close_all = [&]() -> bool {
        CloseState state = ClosePulseForUpdate(dirs, o.pulse_update, mcp_guard);
        while (state == CloseState::Busy && cb.busy && cb.busy()) state = ClosePulseForUpdate(dirs, o.pulse_update, mcp_guard);
        if (state != CloseState::Done) {
            error = state == CloseState::Busy ? L"Pulse is still copying or moving files."
                : state == CloseState::McpGateFailed ? L"Pulse could not pause new MCP connections. Close the MCP client and retry."
                : state == CloseState::ProcessesRemain ? L"Some Pulse processes did not exit. Disconnect any Pulse MCP clients and retry."
                                              : L"Pulse could not be closed.";
            return false;
        }
        StopPulseHosts(dirs, real);
        WaitUntilImageGone(L"Pulse.Index.exe", dirs, 10000);
        return true;
    };
    if (!close_all()) { tx.Abort(); return Fail(kExitPrepareFailed, error, InstallIssue::Running); }

    const bool shared_dialog_layout = std::any_of(files.begin(), files.end(), [](const auto& path) {
        return EqualsNoCase(path, L"PulseDialogAuto64.dll") || EqualsNoCase(path, L"PulseDialogAuto32.dll");
    });
    auto obsolete_dialog_files = (shared_dialog_layout || dialog_version.versioned || dialog_version.app_runtime.versioned)
        ? LegacyDialogFiles(app, manifest_files) : std::vector<std::wstring>{};
    std::erase_if(obsolete_dialog_files, IsDialogVersionFile);
    auto obsolete_files = obsolete_dialog_files;
    const auto retired_runtimes = RetiredRuntimeFiles(files);
    obsolete_files.insert(obsolete_files.end(), retired_runtimes.begin(), retired_runtimes.end());
    auto replacement_files = dialog_version.replacements;
    replacement_files.insert(replacement_files.end(), obsolete_files.begin(), obsolete_files.end());
    for (;;) {
        const auto locks = InspectReplacementLocks(app, replacement_files);
        if (locks.Ready()) break;
        Log(L"Replacement preflight:\n" + DescribeReplacementLocks(locks));
        if (locks.error != ERROR_SUCCESS) {
            tx.Abort();
            return Fail(kExitPrepareFailed, L"Installation file preflight failed (Win32 " + std::to_wstring(locks.error) + L").\n" + DescribeReplacementLocks(locks), InstallIssue::Locked);
        }
        if (!cb.locked || !cb.locked(locks)) {
            tx.Abort();
            return Fail(kExitPrepareFailed, L"Installation files are unavailable. Close the programs using them and retry.\n" + DescribeReplacementLocks(locks), InstallIssue::Locked);
        }
    }
    if (cancelled) { tx.Abort(); return Fail(kExitCancelledDuring, L"Cancelled."); }

    // Keep the old executable available until the new files and associations are verified.
    UpgradePrefs prefs;
    std::wstring previous_directory;
    if (previous && !in_place && real) {
        std::wstring exe, args;
        if (!previous->uninstall_string.empty()) {
            if (!SplitCommandLine(previous->uninstall_string, exe, args)) {
                tx.Abort();
                return Fail(kExitPrepareFailed, L"Cannot parse the previous uninstaller command.", InstallIssue::Scope);
            }
            if (!FileExists(exe)) {
                tx.Abort();
                return Fail(kExitPrepareFailed, L"The previous uninstaller is missing: " + exe, InstallIssue::Scope);
            }
            prefs = CaptureUpgradePrefs(ParentDir(exe) + L"\\pulse.exe");
            previous_directory = ParentDir(exe);
            if (!prefs.Flags().empty()) {
                const auto integration_dir = dialog_version.app_runtime.versioned
                    ? (app + L"\\" + dialog_version.app_runtime.relative_directory)
                    : (dialog_version.versioned ? (app + L"\\" + dialog_version.relative_directory) : tx.StagingDir());
                const auto r = RunProcess(integration_dir + L"\\pulse_integration.exe",
                                          L"--prepare-upgrade --exe " + Quote(prefs.previous_exe) + prefs.Flags(),
                                          true);
                if (!r.started || r.exit_code != 0) {
                    tx.Abort();
                    return Fail(kExitPrepareFailed, L"Cannot preserve the shell integration backup.");
                }
            }

        }
    }

    // 3. Replace files atomically.
    ctx.Phase(Phase::Replacing, L"Replacing files");
    if ((shared_dialog_layout || dialog_version.versioned) && !migration.Prepare(error)) { tx.Abort(); return Fail(kExitPrepareFailed, error); }
    bool early_index_configured = false;
    bool deferred_service_migration = false;
    InstallIssue commit_issue = InstallIssue::Replace;
    auto register_runtime = [&](std::wstring& failure) {
        if (!real) return true;
        if (!RegisterStartPin(app, failure)) return false;
        const auto index_failed = [&](std::wstring reason) {
            commit_issue = InstallIssue::Index;
            failure = std::move(reason);
            return false;
        };
        if (req.tasks.index_service) {
            const auto index = InstalledRuntimeFile(app, L"Pulse.Index.exe");
            bool exists = true;
            const DWORD switched = SwitchServiceRuntime(kServiceName, index, exists);
            if (switched) return index_failed(L"Index service runtime switch failed: " + Win32Error(switched));
            if (!exists) {
                const auto cfg = RunProcess(index, L"--set-index-path " + Quote(target_index_path), true);
                Log(L"Initial index path configuration: launched=" + std::to_wstring(cfg.started) +
                    L" result=" + std::to_wstring(cfg.exit_code));
                early_index_configured = cfg.started && (cfg.exit_code == 0 || cfg.exit_code == ERROR_PARTIAL_COPY);
            }
            if (exists && !SameDirectory(target_index_path, prior_index_path)) {
                deferred_service_migration = true;
                Log(L"Deferring PulseIndex start until post-commit index migration to " + target_index_path);
            } else {
                const auto command = exists ? L"--ensure-service-state" : L"--install";
                const auto r = RunProcess(index, command, true);
                SERVICE_STATUS_PROCESS status{};
                const DWORD query = ReadServiceStatus(kServiceName, status);
                Log(L"Index service configuration: existing=" + std::to_wstring(exists) +
                    L" command=" + command + L" launched=" + std::to_wstring(r.started) +
                    L" result=" + std::to_wstring(r.exit_code) + L" status_error=" + std::to_wstring(query) +
                    L" state=" + std::to_wstring(status.dwCurrentState) +
                    L" win32_exit=" + std::to_wstring(status.dwWin32ExitCode) +
                    L" service_exit=" + std::to_wstring(status.dwServiceSpecificExitCode));
                if (!r.started || r.exit_code != 0) {
                    return index_failed(L"Index service configuration failed (" + std::wstring(command) + L"): " +
                        std::to_wstring(r.exit_code));
                }
                if (query) return index_failed(L"Cannot verify index service: " + Win32Error(query));
            }
        }
        if (!req.tasks.index_service && in_place) {
            const DWORD disabled = DisableService(kServiceName);
            if (disabled) return index_failed(L"Cannot disable index service: " + Win32Error(disabled));
        }
        return true;
    };
    const bool updates_admin_task = dialog_version.versioned || shared_dialog_layout;
    if (!admin_task.Prepare(error, updates_admin_task)) { tx.Abort(); return Fail(kExitPrepareFailed, error); }
    bool admin_auto_start = false;
    if (!tx.Commit(dialog_version.replacements, error, obsolete_files, [&](std::wstring& failure) {
        if (!migration.Apply(failure)) return false;
        if (previous_directory.empty() && !register_runtime(failure)) return false;
        if (real && updates_admin_task) {
            bool enabled = false;
            for (const auto architecture : {dialog_auto::Architecture::X64, dialog_auto::Architecture::X86}) {
                const auto status = dialog_auto::Inspect(architecture);
                if (status.error == ERROR_NOT_SUPPORTED) continue;
                if (status.error) { failure = Win32Error(status.error); return false; }
                enabled = enabled || (status.enabled && IsOwnedDialogDll(app, status.dll_path, architecture));
            }
            const HRESULT root_check = dialog_admin_auto::ValidateInstalledRoot(app, true);
            if (FAILED(root_check)) {
                admin_auto_start = false;
                Log(L"Admin auto task skipped (unsupported root): enabled=" + std::to_wstring(enabled) +
                    L" hr=" + std::to_wstring(static_cast<unsigned long>(root_check)));
            } else {
                // Registered here, inside the rollback; started after the commit, and only
                // when takeover is on. The helper's first step reads the dialog registration,
                // whose mutex this transaction holds until it finishes: starting it here
                // deadlocks until the 15 s readiness wait fails the install.
                admin_auto_start = enabled;
                const auto configured = dialog_admin_auto::Configure(app, false);
                Log(L"Admin auto task: enabled=" + std::to_wstring(enabled) + L" hr=" +
                    std::to_wstring(static_cast<unsigned long>(configured.error)) + L" rollback=" +
                    std::to_wstring(static_cast<unsigned long>(configured.rollback_error)) +
                    L" ready=" + std::to_wstring(configured.running));
                if (FAILED(configured.error)) {
                    admin_auto_start = false;
                    Log(L"Admin auto task registration unavailable; continuing install.");
                }
            }
        }
        return true;
    })) return Fail(kExitFatalInstall, error, commit_issue);
    // A setup that carries DialogBridgeStage deploys Common Files\Pulse\DialogBridge and
    // the broker at install, whether or not takeover is on yet: the broker injects only
    // into a process whose user has turned takeover on. A setup built --dialog-pack (no
    // stage) leaves the bridge to the on-demand pack and cleans it up while takeover is off.
    BridgeStageResult bridge_res{};
    bool strict_bridge_failed = false;
    bool dialog_takeover_enabled = false;
    if (real) {
        // Wait out an on-demand provisioning or removal still running from Pulse.
        // The install goes on either way: the bridge steps below were never fatal.
        const DialogBridgeMaintenanceLock maintenance_lock(60000);
        if (maintenance_lock.error != ERROR_SUCCESS)
            Log(L"DialogBridge maintenance lock unavailable: err=" + std::to_wstring(maintenance_lock.error));
        for (const auto architecture : {dialog_auto::Architecture::X64, dialog_auto::Architecture::X86}) {
            const auto status = dialog_auto::Inspect(architecture);
            if (status.error == ERROR_SUCCESS && status.enabled && !status.conflict) {
                dialog_takeover_enabled = true;
                break;
            }
        }
        // Inspect reads the elevated process's HKCU, which is the admin's when a
        // standard user typed admin credentials. Removing the bridge then would break
        // the user's dialogs, so also look at every signed-in user, and at the marker
        // an on-demand provisioning left for users who are not signed in now.
        if (!dialog_takeover_enabled && AnyUserDialogTakeoverEnabled()) {
            dialog_takeover_enabled = true;
            Log(L"Dialog takeover is on for another signed-in user; keeping DialogBridge.");
        }
        if (!dialog_takeover_enabled && DialogBridgeOptInMarkerPresent()) {
            dialog_takeover_enabled = true;
            Log(L"DialogBridge was provisioned by a user's opt-in; keeping it.");
        }
        const std::wstring staged_bridge = tx.StagingDir() + L"\\DialogBridgeStage";
        const bool bridge_staged = GetFileAttributesW(staged_bridge.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!bridge_staged && !dialog_takeover_enabled) {
            const DWORD cleaned = DisableAndRemoveDialogBridge(previous ? previous->dir : app);
            Log(L"Dialog takeover is off and this setup has no DialogBridgeStage; skipped provisioning (cleanup err=" +
                std::to_wstring(cleaned) + L").");
        } else if (bridge_staged) {
            BridgeStageRequest bridge_req;
            bridge_req.app_dir = app;
            bridge_req.stage_source_dir = staged_bridge;
            bridge_req.host_exe = InstalledRuntimeFile(app, L"pulse.exe");
            if (strict_bridge_payload) {
                if (main_helper64) bridge_req.explorer_bridge_source_x64 = app + L"\\" + helper_relative;
                else bridge_req.explorer_bridge_source_x86 = app + L"\\" + helper_relative;
                if (helper32_payload) bridge_req.explorer_bridge_source_x86 = staged_bridge + L"\\pulse_explorer_bridge32.exe";
                if (main_helper64) bridge_req.core_source_x64 = staged_bridge + L"\\PulseDialogCore64.dll";
                if (core32_payload) bridge_req.core_source_x86 = staged_bridge + L"\\PulseDialogCore32.dll";
            }
            bridge_req.harden_dacl = true;
            bridge_req.configure_service = true;
            bridge_req.start_service = true;
            bridge_req.register_hklm_com = false;
            bridge_res = ProvisionDialogBridge(bridge_req);
            Log(L"DialogBridge provision: err=" + std::to_wstring(bridge_res.error) +
                L" gen=" + std::to_wstring(bridge_res.generation) +
                L" stub64=" + std::to_wstring(bridge_res.stub64_staged ? 1 : 0) +
                L" core64=" + std::to_wstring(bridge_res.core64_staged ? 1 : 0) +
                L" helper64=" + std::to_wstring(bridge_res.explorer_bridge64_staged ? 1 : 0) +
                L" helper32=" + std::to_wstring(bridge_res.explorer_bridge32_staged ? 1 : 0) +
                L" strict_payload=" + std::to_wstring(strict_bridge_payload ? 1 : 0) +
                L" broker_running=" + std::to_wstring(bridge_res.service_running ? 1 : 0) + DescribeBridgeProvisionSteps(bridge_res));
            strict_bridge_failed = strict_bridge_payload && (bridge_res.error != ERROR_SUCCESS ||
                (main_helper64 ? !bridge_res.explorer_bridge64_staged : !bridge_res.explorer_bridge32_staged) ||
                (helper32_payload && !bridge_res.explorer_bridge32_staged));
            // The marker records a user's opt-in, not an install-time deployment.
            if (bridge_res.error == ERROR_SUCCESS && dialog_takeover_enabled) (void)WriteDialogBridgeOptInMarker();
        } else if (has_app_helper) {
            // Takeover is enabled and this installer omits DialogBridgeStage (on-demand pack):
            // refresh host_exe / install_root / pulse_explorer_bridge.exe on an existing CommonBridge.
            const std::wstring common_root = dialog_bridge_paths::CommonDialogBridgeRoot();
            dialog_bridge_paths::ActiveBridgePointer prev_ptr{};
            if (!common_root.empty() &&
                dialog_bridge_paths::ReadActiveBridgePointer(common_root, prev_ptr) == ERROR_SUCCESS &&
                !prev_ptr.disabled && !prev_ptr.core_dir_x64.empty()) {
                BridgeStageRequest refresh_req{};
                refresh_req.core_only = true;
                refresh_req.allow_host_update = true;
                refresh_req.app_dir = app;
                refresh_req.host_exe = InstalledRuntimeFile(app, L"pulse.exe");
                if (main_helper64) refresh_req.explorer_bridge_source_x64 = app + L"\\" + helper_relative;
                else refresh_req.explorer_bridge_source_x86 = app + L"\\" + helper_relative;
                refresh_req.harden_dacl = true;
                bridge_res = ProvisionDialogBridge(refresh_req);
                Log(L"DialogBridge upgrade host/helper refresh: err=" + std::to_wstring(bridge_res.error) +
                    L" gen=" + std::to_wstring(bridge_res.generation));
            }
        }
    }
    tx.Finish();
    // Rebind active HKCU dialog registrations from any legacy DialogBridge\<hash>\ version
    // to the fixed-path Common Files Stub DLL before removing the previous install directory
    // or running legacy version cleanup.
    if (!dialog_version.versioned && dialog_version.app_runtime.versioned && real) {
        if (SUCCEEDED(dialog_admin_auto::ValidateInstalledRoot(app, false))) {
            const HRESULT removed_task = dialog_admin_auto::Remove(app);
            Log(L"Retired legacy admin auto task removal: hr=" + std::to_wstring(static_cast<unsigned long>(removed_task)));
        }
        const std::wstring common_root = !bridge_res.bridge_root.empty()
            ? bridge_res.bridge_root : dialog_bridge_paths::CommonDialogBridgeRoot();
        std::vector<dialog_auto::InstalledDialogDll> stub_targets;
        if (!common_root.empty()) {
            const std::wstring stub64 = common_root + L"\\" + dialog_bridge_paths::kStubDllName64;
            const std::wstring stub32 = common_root + L"\\" + dialog_bridge_paths::kStubDllName32;
            if (FileExists(stub64)) stub_targets.push_back({dialog_auto::Architecture::X64, stub64});
            if (FileExists(stub32)) stub_targets.push_back({dialog_auto::Architecture::X86, stub32});
        }
        if (!stub_targets.empty()) {
            const auto rebound = dialog_auto::RebindStaleRegistration(app, stub_targets);
            Log(L"Dialog stub registration rebind: rebound=" + std::to_wstring(rebound.rebound) + L" retired=" +
                std::to_wstring(rebound.retired) + L" skipped=" + std::to_wstring(rebound.skipped) +
                L" error=" + std::to_wstring(rebound.error) + L" rollback=" + std::to_wstring(rebound.rollback_error));
            if (!previous_directory.empty()) {
                const auto moved = dialog_auto::RebindStaleRegistration(previous_directory, stub_targets);
                Log(L"Previous-dir dialog stub rebind: rebound=" + std::to_wstring(moved.rebound) +
                    L" retired=" + std::to_wstring(moved.retired) + L" error=" + std::to_wstring(moved.error));
            }
        }
    }
    if (!previous_directory.empty()) {
        // After this point neither directory may be rolled back: a failed multi-entry
        // migration can legitimately leave some commands pointing to each executable.
        if (!CompleteDirectoryMove(
            [&](std::wstring& failure) { return RestoreUpgradePrefs(prefs, app, failure); },
            [&](std::wstring& failure) {
                Log(L"Removing previous version: " + previous->uninstall_string);
                UninstallRequest removal;
                removal.app_dir = previous_directory;
                removal.options = o;
                removal.options.pulse_upgrade = true;
                // Use this engine, not an older uninstaller that may ignore upgrade mode.
                const auto removed = RunUninstall(removal, {});
                if (removed.exit_code != 0) {
                    failure = L"The new files and shell associations are installed, but the previous version could not be removed (" +
                        std::to_wstring(removed.exit_code) + L"). The new installation files were kept. " + removed.error;
                    return false;
                }
                if (removed.schedule_self_delete) DeleteFileW((previous_directory + L"\\uninstall.exe").c_str());
                if (previous->inno) RemoveInnoUninstaller(previous_directory);
                RemoveDirectoryW(previous_directory.c_str());
                if (prefs.startup) WriteString(HKEY_CURRENT_USER, 0, kRunKey, L"Pulse",
                    ReplaceExe(*prefs.startup, prefs.previous_exe, app + L"\\pulse.exe"));
                else DeleteValue(HKEY_CURRENT_USER, 0, kRunKey, L"Pulse");
                if (!close_all()) { failure = error; return false; }
                WaitUntilServiceGone(kServiceName, 10000);
                return true;
            }, register_runtime, error)) return Fail(kExitFatalInstall, error, InstallIssue::Move);
    }
    bool cleanup_pending = false;
    size_t versions_removed = 0;
    auto clean_versions = [&](const wchar_t* name, auto cleanup) {
        DialogCleanupReport cleanup_report;
        do {
            cleanup_report = cleanup(app, false, static_cast<bool>(cb.cleanup_locked));
            versions_removed += cleanup_report.deleted_directories.size();
            Log(std::wstring(name) + L" cleanup: removed=" + std::to_wstring(cleanup_report.deleted_directories.size()) +
                L" protected=" + std::to_wstring(cleanup_report.protected_directories.size()) +
                L" blocked=" + std::to_wstring(cleanup_report.blocked_directories.size()) +
                L" retained=" + std::to_wstring(cleanup_report.retained_directories.size()));
            if (!cleanup_report.Retryable() || !cb.cleanup_locked ||
                !cb.cleanup_locked(cleanup_report)) break;
        } while (true);
        if (!cleanup_report.Complete()) {
            cleanup_pending = true;
            Log(std::wstring(name) + L" versions retained; retry cleanup after their owning programs exit.");
        }
    };
    // Move this user's dialog registration to the new version before retiring
    // the old one; a registration left on a deleted version breaks every
    // non-injected open/save dialog. Cleanup also keeps whatever stays registered.
    if (dialog_version.versioned && real) {
        std::vector<dialog_auto::InstalledDialogDll> installed{{dialog_auto::Architecture::X64,
            app + L"\\" + dialog_version.relative_directory + L"\\" + dialog_auto::DllNameFor(dialog_auto::Architecture::X64)}};
        if (dialog_version.machine == IMAGE_FILE_MACHINE_I386) installed[0] = {dialog_auto::Architecture::X86,
            app + L"\\" + dialog_version.relative_directory + L"\\" + dialog_auto::DllNameFor(dialog_auto::Architecture::X86)};
        for (const auto& companion : dialog_version.companions)
            if (companion.machine == IMAGE_FILE_MACHINE_I386) installed.push_back({dialog_auto::Architecture::X86,
                app + L"\\" + companion.relative_directory + L"\\" + dialog_auto::DllNameFor(dialog_auto::Architecture::X86)});
        const auto rebound = dialog_auto::RebindStaleRegistration(app, installed);
        Log(L"Dialog registration rebind: rebound=" + std::to_wstring(rebound.rebound) + L" retired=" +
            std::to_wstring(rebound.retired) + L" skipped=" + std::to_wstring(rebound.skipped) +
            L" error=" + std::to_wstring(rebound.error) + L" rollback=" + std::to_wstring(rebound.rollback_error));
    }
    if (dialog_version.versioned || GetFileAttributesW((app + L"\\DialogBridge").c_str()) != INVALID_FILE_ATTRIBUTES)
        clean_versions(L"Dialog", CleanupDialogVersionsReport);
    if (dialog_version.app_runtime.versioned) clean_versions(L"Application runtime", CleanupAppRuntimeVersionsReport);
    // Remove empty legacy directories only; unregistered user files remain untouched.
    for (auto it = obsolete_dialog_files.rbegin(); it != obsolete_dialog_files.rend(); ++it) {
        auto directory = ParentDir(app + L"\\" + *it);
        while (!SameDirectory(directory, app)) {
            if (!RemoveDirectoryW(directory.c_str())) break;
            directory = ParentDir(directory);
        }
    }
    RemoveDirectoryW((app + L"\\DialogBridgeStage").c_str());
    RemoveDirectoryW((app + L"\\DialogBridge").c_str());

    // 4. Register: uninstall entry, shortcuts, startup.
    ctx.Phase(Phase::Registering, L"Registering Pulse");
    InstallResult result;
    result.app_dir = app;
    result.dialog_cleanup_pending = cleanup_pending;
    result.dialog_versions_removed = versions_removed;
    result.defaults_written = defaults_written;
    bool post_failed = false;
    UninstallEntry entry;
    entry.dir = app;
    entry.version.assign(payload.Info().version.begin(), payload.Info().version.end());
    if (payload.Info().channel == "win81") entry.display_suffix = L" (Windows 8.1 x64)";
    entry.uninstaller = app + L"\\" + kUninstallerName;
    if (o.test) entry.uninstall_args = L" /PULSETEST";  // the test uninstaller must stay on the test key
    entry.tasks = FormatTaskList(req.tasks);
    if (req.tasks.index_service) entry.index_path = target_index_path;
    entry.estimated_kb = (total_bytes - payload.SharedBytesAt(app)) / 1024;
    const RegLocation where = real ? RegLocation{HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY}
                                   : RegLocation{HKEY_CURRENT_USER, KEY_WOW64_64KEY};
    if (!WriteUninstallEntry(where, UninstallKey(o), entry, error)) return Fail(kExitFatalInstall, error, InstallIssue::Register);
    if (previous && previous->inno && in_place) RemoveInnoUninstaller(app);

    const std::wstring group = KnownFolder(real ? FOLDERID_CommonPrograms : FOLDERID_Programs) +
                               (real ? L"\\Pulse" : L"\\Pulse Test");
    const bool chinese = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
    if (!EnsureShortcut(group + L"\\Pulse.lnk", app + L"\\pulse.exe", L"", app, L"Pulse", error))
        Log(L"Shortcut: " + error);
    // Inno named it "{cm:UninstallProgram,Pulse}"; replace the Inno one in place.
    const std::wstring uninstall_lnk = group + (chinese ? L"\\卸载 Pulse.lnk" : L"\\Uninstall Pulse.lnk");
    DeleteFileW(uninstall_lnk.c_str());
    if (!EnsureShortcut(uninstall_lnk, entry.uninstaller, L"", app, L"", error)) Log(L"Shortcut: " + error);
    const std::wstring desktop = KnownFolder(real ? FOLDERID_PublicDesktop : FOLDERID_Desktop);
    const std::wstring desktop_link = desktop + (real ? L"\\Pulse.lnk" : L"\\Pulse Test.lnk");
    // Existing shortcuts also need the activation entry when an upgrade does
    // not request creation of a desktop shortcut.
    if (req.tasks.desktop_icon || GetFileAttributesW(desktop_link.c_str()) != INVALID_FILE_ATTRIBUTES) {
        if (!EnsureShortcut(desktop_link, app + L"\\pulse.exe", L"", app,
                            L"Pulse", error))
            Log(L"Shortcut: " + error);
    }
    if (real && req.tasks.startup && !o.pulse_update)
        WriteString(HKEY_CURRENT_USER, 0, kRunKey, L"Pulse", Quote(app + L"\\pulse.exe"));

    // 5. Post-install configuration (CurStepChanged ssPostInstall + [Run]).
    result.startup = real && req.tasks.startup;
    if (real) {
        if (req.tasks.index_service) ctx.Phase(Phase::IndexService, L"Configuring the index service");
        if (req.tasks.index_service) {
            if (early_index_configured) {
                result.index_configured = true;
            } else {
                const auto index_exe = InstalledRuntimeFile(app, L"Pulse.Index.exe");
                const auto configured = RunProcess(index_exe, L"--set-index-path " + Quote(target_index_path), true);
                const bool path_ok = configured.started && (configured.exit_code == 0 || configured.exit_code == ERROR_PARTIAL_COPY);
                result.index_configured = path_ok;
                if (!path_ok) {
                    post_failed = true;
                    result.error = L"Index location migration failed: " + std::to_wstring(configured.exit_code);
                    Log(result.error);
                    WriteString(where.root, where.view, UninstallKey(o), L"Pulse Setup: Index Path", ConfiguredIndexPath());
                    if (deferred_service_migration)
                        RunProcess(index_exe, L"--ensure-service-state", true);
                }
            }
            SERVICE_STATUS_PROCESS status{};
            const DWORD query = ReadServiceStatus(kServiceName, status);
            result.index_running = !query && status.dwCurrentState == SERVICE_RUNNING;
            Log(L"Index service final state: query=" + std::to_wstring(query) +
                L" state=" + std::to_wstring(status.dwCurrentState) +
                L" win32_exit=" + std::to_wstring(status.dwWin32ExitCode));
            if (query) {
                post_failed = true;
                result.index_configured = false;
                result.error = L"Cannot query installed index service: " + Win32Error(query);
                Log(result.error);
            }
        } else if (in_place && ServiceExists(kServiceName)) {
            const auto removed = RunProcess(InstalledRuntimeFile(app, L"Pulse.Index.exe"), L"--uninstall", true);
            if (!removed.started || removed.exit_code != 0) {
                post_failed = true;
                result.error = L"Disabled index service remains pending removal: " + std::to_wstring(removed.exit_code);
                Log(result.error);
            }
        }
        if (admin_auto_start) {
            // Not fatal: the logon task starts the helper at the next sign-in anyway.
            migration.ReleaseLock();
            const auto started = dialog_admin_auto::Configure(app, true);
            Log(L"Admin auto task start: hr=" + std::to_wstring(static_cast<unsigned long>(started.error)) +
                L" rollback=" + std::to_wstring(static_cast<unsigned long>(started.rollback_error)) +
                L" ready=" + std::to_wstring(started.running));
        }
        ctx.Phase(Phase::SeedVerbs, L"Caching context-menu verbs");
        const auto seed = RunProcess(app + L"\\pulse.exe", L"--seed-shell-verbs", true, app);
        Log(L"Seed shell verbs: " + std::to_wstring(seed.exit_code));
        result.verbs_seeded = seed.started && seed.exit_code == 0;
    }

    // GetCustomSetupExitCode: only unattended updates report post-install failures.
    if (post_failed) result.issue = InstallIssue::Index;
    if (strict_bridge_failed) {
        result.issue = InstallIssue::Explorer;
        result.error = L"Application files were installed, but Explorer bridge provisioning failed (Win32 " +
            std::to_wstring(bridge_res.error ? bridge_res.error : ERROR_INVALID_DATA) + L").";
    }
    result.exit_code = (strict_bridge_failed || (o.pulse_update && post_failed)) ? kExitFailed : kExitOk;
    if (real && strict_bridge_payload && result.exit_code == kExitOk) {
        // Data-only receipt, scoped to the committed generation. It also lets
        // the normal desktop user recover an offline/no-Explorer installation.
        const auto helper = InstalledRuntimeFile(app, legacy_delivery_maintenance::kHelper);
        if (!helper.empty() && FileExists(helper)) {
            if (WriteString(where.root, where.view, UninstallKey(o), legacy_delivery_maintenance::kReceipt, ParentDir(helper))) {
                const HRESULT hr = LaunchMaintenanceFromDesktop(helper, app);
                Log(L"Desktop-user legacy delivery maintenance request: hr=" + std::to_wstring(static_cast<unsigned long>(hr)));
            } else Log(L"Legacy delivery maintenance receipt write failed");
        }
    }
    ctx.Phase(Phase::Done, L"Done, exit code " + std::to_wstring(result.exit_code));
    return result;
}

}  // namespace pulse::setup
