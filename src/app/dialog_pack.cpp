#include "dialog_pack.h"
#include "pack_installer.h"
#include "../common/dialog_bridge_paths.h"
#include "../common/preview_packs.h"
#include <shellapi.h>
#include <filesystem>
#include <mutex>

#if defined(PULSE_DIALOG_PACK_NO_CATALOG)
#elif __has_include("dialog_pack_catalog.h")
#include "dialog_pack_catalog.h"
#define PULSE_HAS_DIALOG_PACK_CATALOG 1
#endif

namespace pulse::app {
namespace {

#ifndef PULSE_HAS_DIALOG_PACK_CATALOG
constexpr PackRelease kDialogPackRelease{L"dialog", L"0", L"https://invalid/", nullptr, 0};
#endif

constexpr const wchar_t* kRequiredBridgeFiles[] = {
    dialog_bridge_paths::kStubDllName64,
    dialog_bridge_paths::kCoreDllName64,
    dialog_bridge_paths::kBrokerExeName,
    dialog_bridge_paths::kOverlayExeName,
};

std::wstring ModuleDirectory() {
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!n || n >= path.size()) return {};
    path.resize(n);
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring{} : path.substr(0, slash);
}

bool HasBundledBridgeFiles(const std::wstring& dir) {
    if (dir.empty()) return false;
    for (const wchar_t* name : kRequiredBridgeFiles) {
        if (!packs::IsRegularFile(dir + L"\\" + name)) return false;
    }
    return true;
}

struct Verified {
    std::mutex mu;
    std::wstring directory;
    std::vector<HANDLE> held;
    void Release() {
        for (HANDLE h : held) CloseHandle(h);
        held.clear();
        directory.clear();
    }
};

Verified& Cache() {
    static Verified* cache = new Verified;
    return *cache;
}

DialogPackState VerifyCached(std::wstring* directory) {
    const std::wstring module_dir = ModuleDirectory();
    if (HasBundledBridgeFiles(module_dir)) {
        if (directory) *directory = module_dir;
        return DialogPackState::Bundled;
    }
    const PackRelease& release = DialogPackRelease();
    if (!release.file_count) return DialogPackState::Unavailable;
    Verified& cache = Cache();
    std::lock_guard lock(cache.mu);
    if (cache.directory.empty()) {
        std::vector<HANDLE> hold;
        const ContentPackCheck check = CheckContentPack(release, packs::PacksRoot(), &hold);
        if (check.state != DialogPackState::Ready) return check.state;
        cache.directory = check.directory;
        cache.held = std::move(hold);
    }
    if (directory) *directory = cache.directory;
    return DialogPackState::Ready;
}

std::wstring QuoteArg(const std::wstring& value) {
    std::wstring out = L"\"";
    for (wchar_t c : value) out += c;
    out += L"\"";
    return out;
}

DWORD RunSetupMaintenanceElevated(const std::wstring& setup_exe, const std::wstring& params) {
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    sei.lpVerb = L"runas";
    sei.lpFile = setup_exe.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        const DWORD err = GetLastError();
        return err ? err : ERROR_GEN_FAILURE;
    }
    WaitForSingleObject(sei.hProcess, 120000);
    DWORD exit_code = ERROR_GEN_FAILURE;
    if (!GetExitCodeProcess(sei.hProcess, &exit_code)) exit_code = GetLastError();
    CloseHandle(sei.hProcess);
    return exit_code == 0 ? ERROR_SUCCESS : exit_code;
}

} // namespace

const PackRelease& DialogPackRelease() noexcept { return kDialogPackRelease; }

bool DialogPackAvailable() {
    if (DialogPackRelease().file_count > 0) return true;
    return HasBundledBridgeFiles(ModuleDirectory());
}

DialogPackState QueryDialogPackState() { return VerifyCached(nullptr); }

bool AcquireVerifiedDialogPackFiles(std::wstring& out_directory, std::vector<HANDLE>& out_holds, DWORD& out_error) {
    out_directory.clear();
    for (HANDLE h : out_holds) CloseHandle(h);
    out_holds.clear();
    out_error = ERROR_SUCCESS;

    const std::wstring module_dir = ModuleDirectory();
    if (HasBundledBridgeFiles(module_dir)) {
        for (const wchar_t* name : kRequiredBridgeFiles) {
            const std::wstring file = module_dir + L"\\" + name;
            HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                out_error = GetLastError();
                for (HANDLE opened : out_holds) CloseHandle(opened);
                out_holds.clear();
                return false;
            }
            out_holds.push_back(h);
        }
        out_directory = module_dir;
        return true;
    }

    const PackRelease& release = DialogPackRelease();
    if (!release.file_count) {
        out_error = ERROR_FILE_NOT_FOUND;
        return false;
    }
    const ContentPackCheck check = CheckContentPack(release, packs::PacksRoot(), &out_holds);
    if (check.state != DialogPackState::Ready) {
        for (HANDLE opened : out_holds) CloseHandle(opened);
        out_holds.clear();
        out_error = (check.state == DialogPackState::Damaged) ? ERROR_CRC : ERROR_FILE_NOT_FOUND;
        return false;
    }
    out_directory = check.directory;
    return true;
}

std::wstring LocateDialogPackFile(const wchar_t* filename) {
    if (!filename || !*filename) return {};
    std::wstring dir;
    const DialogPackState state = VerifyCached(&dir);
    if (!DialogPackReady(state) || dir.empty()) return {};
    const std::wstring candidate = dir + L"\\" + filename;
    return packs::IsRegularFile(candidate) ? candidate : std::wstring{};
}

void ForgetVerifiedDialogPack() {
    Verified& cache = Cache();
    std::lock_guard lock(cache.mu);
    cache.Release();
}

bool RemoveDialogPack(DWORD& error) {
    error = ERROR_SUCCESS;
    const std::wstring root = packs::PacksRoot();
    if (root.empty()) { error = ERROR_PATH_NOT_FOUND; return false; }
    ForgetVerifiedDialogPack();
    const std::wstring directory = root + L"\\" + DialogPackRelease().key;
    if (GetFileAttributesW(directory.c_str()) == INVALID_FILE_ATTRIBUTES) return true;
    if (RemovePackTree(directory)) return true;
    error = GetLastError();
    if (error == ERROR_SUCCESS || error == ERROR_NO_MORE_FILES || error == ERROR_DIR_NOT_EMPTY)
        error = ERROR_SHARING_VIOLATION;
    return false;
}

bool QueryDialogBrokerRunning() noexcept {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"PulseDialogBroker", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return false;
    }
    SERVICE_STATUS_PROCESS status{};
    DWORD needed = 0;
    const BOOL ok = QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO,
                                         reinterpret_cast<BYTE*>(&status), sizeof(status), &needed);
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok && status.dwCurrentState == SERVICE_RUNNING;
}

std::wstring ResolveDialogInstallRoot() {
    namespace fs = std::filesystem;
    const std::wstring module_dir = ModuleDirectory();
    if (module_dir.empty()) return {};
    auto has_pointer = [](const fs::path& p) {
        std::error_code ec;
        return fs::exists(p / L"app-current.json", ec) || fs::exists(p / L"dialog-current.json", ec);
    };
    const fs::path dir(module_dir);
    if (has_pointer(dir)) return dir.wstring();
    const fs::path grand = dir.parent_path().parent_path();
    if (!grand.empty() && has_pointer(grand)) return grand.wstring();
    const fs::path parent = dir.parent_path();
    if (!parent.empty() && has_pointer(parent)) return parent.wstring();
    if (packs::IsRegularFile((dir / L"pulse_setup.exe").wstring())) return dir.wstring();
    return {};
}

DWORD ProvisionDialogBridgeFromVerifiedPack() {
    const std::wstring install_root = ResolveDialogInstallRoot();
    if (install_root.empty()) return ERROR_PATH_NOT_FOUND;

    std::wstring setup_exe = install_root + L"\\uninstall.exe";
    if (!packs::IsRegularFile(setup_exe)) {
        const std::wstring dev_setup = ModuleDirectory() + L"\\pulse_setup.exe";
        if (packs::IsRegularFile(dev_setup)) setup_exe = dev_setup;
        else return ERROR_FILE_NOT_FOUND;
    }

    std::wstring stage_dir;
    std::vector<HANDLE> holds;
    DWORD verify_err = ERROR_SUCCESS;
    if (!AcquireVerifiedDialogPackFiles(stage_dir, holds, verify_err)) {
        return verify_err ? verify_err : ERROR_FILE_NOT_FOUND;
    }
    struct HoldGuard {
        std::vector<HANDLE>& handles;
        ~HoldGuard() { for (HANDLE h : handles) CloseHandle(h); handles.clear(); }
    } guard{holds};

    std::wstring params = L"/PROVISION-DIALOG-BRIDGE /SILENT /VERYSILENT /SUPPRESSMSGBOXES /DIR=" +
                          QuoteArg(install_root) + L" /STAGEDIR=" + QuoteArg(stage_dir);
    const std::wstring helper = ModuleDirectory() + L"\\pulse_explorer_bridge.exe";
    if (packs::IsRegularFile(helper)) {
        params += L" /EXPLORERBRIDGE=" + QuoteArg(helper);
    }
    return RunSetupMaintenanceElevated(setup_exe, params);
}

DWORD DisableDialogBridgeServiceElevated() {
    const std::wstring install_root = ResolveDialogInstallRoot();
    if (install_root.empty()) return ERROR_SUCCESS;

    std::wstring setup_exe = install_root + L"\\uninstall.exe";
    if (!packs::IsRegularFile(setup_exe)) {
        const std::wstring dev_setup = ModuleDirectory() + L"\\pulse_setup.exe";
        if (packs::IsRegularFile(dev_setup)) setup_exe = dev_setup;
        else return ERROR_SUCCESS;
    }
    const std::wstring params = L"/DISABLE-DIALOG-BRIDGE /SILENT /VERYSILENT /SUPPRESSMSGBOXES /DIR=" +
                                QuoteArg(install_root);
    return RunSetupMaintenanceElevated(setup_exe, params);
}

} // namespace pulse::app
