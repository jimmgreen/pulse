#include "setup_dialog_bridge.h"

#include "setup_common.h"
#include "setup_service.h"
#include "../common/dialog_bridge_paths.h"
#include "../common/dialog_com_hklm.h"

#include <bcrypt.h>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <vector>
#include <string_view>

namespace pulse::setup {
namespace {

namespace fs = std::filesystem;
namespace paths = pulse::dialog_bridge_paths;

struct ScHandle {
    SC_HANDLE h = nullptr;
    ~ScHandle() { if (h) CloseServiceHandle(h); }
};

bool ExistsFile(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::string Sha256HandleHex(HANDLE file) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        return {};
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, res_len = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &res_len, 0) == 0 && obj_len > 0) {
            std::vector<UCHAR> obj(obj_len);
            if (BCryptCreateHash(alg, &hash, obj.data(), obj_len, nullptr, 0, 0) == 0) {
                std::vector<UCHAR> buf(64 * 1024);
                DWORD read = 0;
                bool ok = true;
                for (;;) {
                    if (!ReadFile(file, buf.data(), static_cast<DWORD>(buf.size()), &read, nullptr)) { ok = false; break; }
                    if (read == 0) break;
                    if (BCryptHashData(hash, buf.data(), read, 0) != 0) { ok = false; break; }
                }
                UCHAR digest[32]{};
                if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                    hex.reserve(64);
                    static constexpr char kHex[] = "0123456789abcdef";
                    for (UCHAR b : digest) {
                        hex.push_back(kHex[(b >> 4) & 0xFu]);
                        hex.push_back(kHex[b & 0xFu]);
                    }
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return hex;
}

std::string Sha256FileHex(const std::wstring& path) noexcept {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    const auto hex = Sha256HandleHex(file);
    CloseHandle(file);
    return hex;
}

std::string PairDigest(const std::string& core, const std::string& helper) {
    const std::string input = "PulseExplorerBridgeV1\n" + core + "\n" + helper;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    UCHAR digest[32]{};
    std::string output;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                              static_cast<ULONG>(input.size()), 0) == 0 &&
                BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                for (const auto byte : digest) {
                    output += "0123456789abcdef"[byte >> 4];
                    output += "0123456789abcdef"[byte & 15];
                }
            }
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return output;
}

DWORD StageImmutableVerified(const std::wstring& source, const std::wstring& target,
                             const std::string& digest) {
    if (digest.size() != 64) return ERROR_INVALID_DATA;
    if (!CopyFileW(source.c_str(), target.c_str(), TRUE)) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return error;
    }
    return Sha256FileHex(target) == digest ? ERROR_SUCCESS : ERROR_CRC;
}

std::wstring AsciiToWide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

bool SameDigestFiles(const std::wstring& a, const std::wstring& b) noexcept {
    if (!ExistsFile(a) || !ExistsFile(b)) return false;
    const auto ha = Sha256FileHex(a);
    return !ha.empty() && ha == Sha256FileHex(b);
}

// "name=sha256,name=sha256" -> validated (name, digest) pairs.
// Rejects empty, malformed, duplicate or unsafe entries; the caller treats
// anything less than a full set as a hard failure.
std::vector<std::pair<std::wstring, std::string>> ParsePins(const std::wstring& pins) {
    std::vector<std::pair<std::wstring, std::string>> out;
    size_t start = 0;
    while (start <= pins.size()) {
        size_t end = pins.find(L',', start);
        if (end == std::wstring::npos) end = pins.size();
        const std::wstring entry = pins.substr(start, end - start);
        start = end + 1;
        if (entry.empty()) continue;
        const size_t eq = entry.find(L'=');
        if (eq == std::wstring::npos || eq == 0 || eq + 1 >= entry.size()) return {};
        const std::wstring name = entry.substr(0, eq);
        const std::wstring hex = entry.substr(eq + 1);
        if (hex.size() != 64) return {};
        for (wchar_t c : hex) {
            const bool ok = (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
            if (!ok) return {};
        }
        // Plain file name only: no separators, no drive-relative paths, no dot-dot.
        if (name.find_first_of(L"\\/:*?\"<>|") != std::wstring::npos || name == L"." || name == L"..") return {};
        for (const auto& existing : out) {
            if (CompareStringOrdinal(existing.first.c_str(), -1, name.c_str(), -1, TRUE) == CSTR_EQUAL) return {};
        }
        std::string digest;
        digest.reserve(hex.size());
        for (wchar_t c : hex) digest.push_back(static_cast<char>(c));
        out.emplace_back(name, std::move(digest));
    }
    return out;
}

std::wstring BaseName(std::wstring path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

} // namespace

DWORD VerifyStagedDialogPack(const std::wstring& stage_dir, const std::wstring& admin_auto_path,
                             const std::wstring& explorer_bridge_path,
                             const std::wstring& pins) noexcept {
    try {
        const auto parsed = ParsePins(pins);
        if (parsed.empty()) return ERROR_INVALID_DATA;
        if (stage_dir.empty()) return ERROR_PATH_NOT_FOUND;

        // Every verified file stays open with FILE_SHARE_READ only until this call
        // returns. That does not protect a later copy: callers verify a directory
        // only administrators can write (see CopyPinnedDialogPack).
        std::vector<HANDLE> holds;
        struct HoldGuard {
            std::vector<HANDLE>& handles;
            ~HoldGuard() { for (HANDLE h : handles) CloseHandle(h); handles.clear(); }
        } guard{holds};

        const auto verify_one = [&](const std::wstring& path, const std::string& expected) -> DWORD {
            const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                const DWORD error = GetLastError();
                return error == ERROR_FILE_NOT_FOUND ? ERROR_FILE_NOT_FOUND : error;
            }
            holds.push_back(file);
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(file, &info)) return ERROR_READ_FAULT;
            if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
                return ERROR_INVALID_NAME;
            }
            return Sha256FileHex(path) == expected ? ERROR_SUCCESS : ERROR_CRC;
        };

        for (const auto& [name, digest] : parsed) {
            // The helper and the explorer bridge are not downloaded pack files; they ride
            // along in the install under their own path and are pinned by name here too.
            const bool is_helper = CompareStringOrdinal(name.c_str(), -1, L"PulseDialogAdminAuto.exe", -1, TRUE) == CSTR_EQUAL;
            const bool is_explorer = CompareStringOrdinal(name.c_str(), -1, L"pulse_explorer_bridge.exe", -1, TRUE) == CSTR_EQUAL;
            std::wstring candidate = stage_dir + L"\\" + name;
            if (is_helper && !admin_auto_path.empty()) candidate = admin_auto_path;
            if (is_explorer && !explorer_bridge_path.empty()) candidate = explorer_bridge_path;
            const DWORD error = verify_one(candidate, digest);
            if (error != ERROR_SUCCESS) return error;
        }

        // Files the pack never pins (32-bit sidecars, inject32, the explorer bridge)
        // are staged only when ProvisionDialogBridge itself is about to stage them,
        // and the pin list must not have dropped one. Extra files cannot be pinned,
        // so they are refused outright: an unverified binary must never gain entry
        // just because the catalog happens not to cover it.
        static constexpr const wchar_t* kUnpinnedStageFiles[] = {
            dialog_bridge_paths::kStubDllName32,
            dialog_bridge_paths::kCoreDllName32,
            dialog_bridge_paths::kInject32ExeName,
        };
        for (const wchar_t* name : kUnpinnedStageFiles) {
            if (!name || !*name) continue;
            const std::wstring candidate = stage_dir + L"\\" + name;
            if (!ExistsFile(candidate)) continue;
            bool pinned = false;
            for (const auto& [pinned_name, ignored] : parsed) {
                if (CompareStringOrdinal(pinned_name.c_str(), -1, name, -1, TRUE) == CSTR_EQUAL) {
                    pinned = true;
                    break;
                }
            }
            if (!pinned) return ERROR_INVALID_DATA;
        }
        return ERROR_SUCCESS;
    } catch (...) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

namespace {

// Copies one regular file without following a reparse point at the source, so a
// link planted in the user-writable stage cannot make the elevated side read
// another file. The destination must not exist yet.
DWORD CopyRegularFileNoFollow(const std::wstring& src, const std::wstring& dst) noexcept {
    const HANDLE in = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(in, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        CloseHandle(in);
        return ERROR_INVALID_NAME;
    }
    const HANDLE out = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        CloseHandle(in);
        return error;
    }
    DWORD error = ERROR_SUCCESS;
    std::vector<BYTE> buffer(1 << 20);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(in, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            error = GetLastError();
            break;
        }
        if (!read) break;
        DWORD written = 0;
        if (!WriteFile(out, buffer.data(), read, &written, nullptr) || written != read) {
            error = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
            break;
        }
    }
    if (!error && !FlushFileBuffers(out)) error = GetLastError();
    CloseHandle(out);
    CloseHandle(in);
    if (error) DeleteFileW(dst.c_str());
    return error;
}

} // namespace

DWORD CopyPinnedDialogPack(const std::wstring& stage_dir, const std::wstring& protected_dir,
                           const std::wstring& pins, bool harden_dacl) noexcept {
    try {
        const auto parsed = ParsePins(pins);
        if (parsed.empty()) return ERROR_INVALID_DATA;
        if (stage_dir.empty() || protected_dir.empty()) return ERROR_PATH_NOT_FOUND;
        // A directory that already exists may hold files someone else put there.
        if (GetFileAttributesW(protected_dir.c_str()) != INVALID_FILE_ATTRIBUTES) return ERROR_ALREADY_EXISTS;

        std::error_code ec;
        if (harden_dacl) {
            if (const DWORD error = paths::EnsureProtectedBridgeDirectory(protected_dir, true)) return error;
        } else {
            fs::create_directories(protected_dir, ec);
            if (ec) return ERROR_CANNOT_MAKE;
        }
        const auto fail = [&](DWORD error) {
            fs::remove_all(protected_dir, ec);
            return error;
        };
        for (const auto& [name, ignored] : parsed) {
            const DWORD error = CopyRegularFileNoFollow(stage_dir + L"\\" + name, protected_dir + L"\\" + name);
            if (error) return fail(error);
        }
        const DWORD verified = VerifyStagedDialogPack(protected_dir, L"", L"", pins);
        return verified ? fail(verified) : ERROR_SUCCESS;
    } catch (...) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

namespace {

// Replaces `dst` safely even if a running process currently holds `dst` mapped as a DLL/EXE:
// renames the locked image to `dst.old.<tick>` and schedules delete-on-reboot before copying.
DWORD StageFileSafe(const std::wstring& src, const std::wstring& dst) noexcept {
    if (!ExistsFile(src)) return ERROR_FILE_NOT_FOUND;
    if (SameDigestFiles(src, dst)) return ERROR_SUCCESS;

    const std::wstring tmp = dst + L".new." + std::to_wstring(GetCurrentProcessId()) +
                             L"." + std::to_wstring(GetTickCount64());
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) {
        return GetLastError();
    }

    if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return ERROR_SUCCESS;
    }

    const DWORD move_err = GetLastError();
    if (move_err == ERROR_ACCESS_DENIED || move_err == ERROR_SHARING_VIOLATION) {
        const std::wstring retired = dst + L".old." + std::to_wstring(GetTickCount64());
        if (MoveFileExW(dst.c_str(), retired.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            MoveFileExW(retired.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                return ERROR_SUCCESS;
            }
            // Roll back rename if second move failed.
            MoveFileExW(retired.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    const DWORD final_err = GetLastError();
    DeleteFileW(tmp.c_str());
    return final_err ? final_err : move_err;
}

std::wstring FindSourceFile(const std::wstring& stage_dir, const std::wstring& app_dir,
                            const wchar_t* filename) {
    if (!stage_dir.empty()) {
        const std::wstring p1 = stage_dir + L"\\" + filename;
        if (ExistsFile(p1)) return p1;
    }
    if (!app_dir.empty()) {
        const std::wstring p2 = app_dir + L"\\DialogBridgeStage\\" + filename;
        if (ExistsFile(p2)) return p2;
        const std::wstring p3 = app_dir + L"\\" + filename;
        if (ExistsFile(p3)) return p3;
    }
    return {};
}

bool PlainDirectory(const fs::path& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}

// Version directories are immutable and flat: one Core, optionally one Shell helper.
// Unknown entries, digest mismatches and an in-use member retain the whole version.
void PruneVerifiedCoreVersion(const fs::path& dir) {
    const std::wstring key = dir.filename().wstring();
    if ((key.size() != 16 && key.size() != 64) ||
        key.find_first_not_of(L"0123456789abcdef") != key.npos || !PlainDirectory(dir)) return;
    fs::path core, helper;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename();
        if ((name == paths::kCoreDllName64 || name == paths::kCoreDllName32) && core.empty()) core = it->path();
        else if (name == paths::kExplorerBridgeExeName && helper.empty()) helper = it->path();
        else return;
    }
    if (ec || core.empty()) return;
    const fs::path* members[] = { &core, &helper };
    struct HeldFiles {
        HANDLE files[2]{ INVALID_HANDLE_VALUE, INVALID_HANDLE_VALUE };
        void Close() noexcept { for (auto& f : files) if (f != INVALID_HANDLE_VALUE) { CloseHandle(f); f = INVALID_HANDLE_VALUE; } }
        ~HeldFiles() { Close(); }
    } held;
    auto& handles = held.files;
    const size_t count = helper.empty() ? 1 : 2;
    size_t opened = 0, marked = 0;
    for (; opened < count; ++opened) {
        HANDLE file = CreateFileW(members[opened]->c_str(), DELETE | GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) break;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(file, &info) || info.nNumberOfLinks != 1 ||
            info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            CloseHandle(file);
            break;
        }
        handles[opened] = file;
    }
    FILE_DISPOSITION_INFO remove{ TRUE };
    if (opened == count) {
        // Hash the exact files we hold for deletion, not paths which might have been replaced.
        const auto core_hash = Sha256HandleHex(handles[0]);
        const auto helper_hash = helper.empty() ? std::string{} : Sha256HandleHex(handles[1]);
        if (core_hash.size() != 64 || (!helper.empty() && helper_hash.size() != 64) ||
            AsciiToWide(helper.empty() ? core_hash.substr(0, 16) : PairDigest(core_hash, helper_hash)) != key) return;
        for (; marked < count; ++marked)
            if (!SetFileInformationByHandle(handles[marked], FileDispositionInfo, &remove, sizeof(remove))) break;
    }
    if (marked != count) {
        FILE_DISPOSITION_INFO keep{ FALSE };
        for (size_t i = 0; i < marked; ++i)
            SetFileInformationByHandle(handles[i], FileDispositionInfo, &keep, sizeof(keep));
    }
    held.Close();
    if (marked == count) RemoveDirectoryW(dir.c_str()); // empty only
}

bool StaleStagedFilename(std::wstring_view name) {
    auto decimal = [](std::wstring_view part) {
        return !part.empty() && part.find_first_not_of(L"0123456789") == part.npos;
    };
    for (const std::wstring_view file : {paths::kStubDllName64, paths::kStubDllName32,
            paths::kBrokerExeName, paths::kInject32ExeName, paths::kOverlayExeName}) {
        if (!name.starts_with(file)) continue;
        auto suffix = name.substr(file.size());
        if (suffix.starts_with(L".old.")) return decimal(suffix.substr(5));
        if (!suffix.starts_with(L".new.")) continue;
        suffix.remove_prefix(5);
        const auto sep = suffix.find(L'.');
        return sep != suffix.npos && decimal(suffix.substr(0, sep)) && decimal(suffix.substr(sep + 1));
    }
    return false;
}

void PruneObsoleteCoreVersions(const std::wstring& versions_root,
                               const std::wstring& keep_x64,
                               const std::wstring& keep_x86,
                               const std::wstring& prev_x64,
                               const std::wstring& prev_x86) noexcept {
    try {
        std::error_code ec;
        if (!PlainDirectory(versions_root)) return;
        auto should_keep = [&](const std::wstring& path) {
            auto eq = [&](const std::wstring& target) {
                return !target.empty() &&
                       CompareStringOrdinal(path.c_str(), -1, target.c_str(), -1, TRUE) == CSTR_EQUAL;
            };
            return eq(keep_x64) || eq(keep_x86) || eq(prev_x64) || eq(prev_x86);
        };
        std::vector<fs::path> dirs;
        for (fs::directory_iterator it(versions_root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code type_ec;
            if (it->is_directory(type_ec) && !type_ec) dirs.push_back(it->path());
        }
        for (const auto& dir_path : dirs) {
            if (!should_keep(dir_path.wstring())) {
                PruneVerifiedCoreVersion(dir_path);
            }
        }
    } catch (...) {}
}

void PruneStaleBridgeArtifacts(const std::wstring& bridge_root) noexcept {
    try {
        std::error_code ec;
        if (!PlainDirectory(bridge_root)) return;
        std::vector<fs::path> stale;
        for (fs::directory_iterator it(bridge_root, ec), end; !ec && it != end; it.increment(ec)) {
            const DWORD attrs = GetFileAttributesW(it->path().c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) continue;
            const std::wstring name = it->path().filename().wstring();
            if (StaleStagedFilename(name)) {
                stale.push_back(it->path());
            }
        }
        for (const auto& file : stale) {
            DeleteFileW(file.c_str()); // Best-effort; locked files remain scheduled for reboot removal.
        }
    } catch (...) {}
}

} // namespace

DWORD InstallOrUpdateDialogBrokerService(const std::wstring& broker_exe, bool start_now,
                                         bool& running_out, BrokerServiceDiagnostic* diagnostic) noexcept {
    BrokerServiceDiagnostic fallback;
    auto& diag = diagnostic ? *diagnostic : fallback;
    diag = {};
    diag.step = L"validate_broker_binary";
    running_out = false;
    if (broker_exe.empty() || !ExistsFile(broker_exe)) return ERROR_FILE_NOT_FOUND;

    diag.step = L"OpenSCManagerW";
    ScHandle scm{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT)};
    if (!scm.h) return GetLastError();

    const std::wstring bin_cmd = L"\"" + broker_exe + L"\"";
    diag.step = L"OpenServiceW";
    ScHandle svc{OpenServiceW(scm.h, kDialogBrokerServiceName,
                              SERVICE_CHANGE_CONFIG | SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS)};
    if (!svc.h) {
        const DWORD open_err = GetLastError();
        if (open_err != ERROR_SERVICE_DOES_NOT_EXIST) return open_err;
        diag.step = L"CreateServiceW";
        svc.h = CreateServiceW(
            scm.h,
            kDialogBrokerServiceName,
            L"Pulse Dialog Broker",
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            bin_cmd.c_str(),
            nullptr, nullptr, nullptr,
            nullptr, // LocalSystem
            nullptr);
        if (!svc.h) return GetLastError();
    } else {
        StopService(kDialogBrokerServiceName, 10000);
        diag.step = L"ChangeServiceConfigW";
        if (!ChangeServiceConfigW(
                svc.h, SERVICE_WIN32_OWN_PROCESS, SERVICE_NO_CHANGE, SERVICE_ERROR_NORMAL,
                bin_cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, L"Pulse Dialog Broker")) {
            return GetLastError();
        }
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(
        L"Coordinates Pulse native file dialog integration across desktop and elevated applications.");
    if (!ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_DESCRIPTION, &desc)) diag.description_error = GetLastError();

    // Configure automatic crash recovery: restart after 5s/15s, reset counter after 1 day.
    SC_ACTION actions[3]{
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 15000},
        {SC_ACTION_NONE, 0},
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 86400;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    if (!ChangeServiceConfig2W(svc.h, SERVICE_CONFIG_FAILURE_ACTIONS, &failure)) diag.recovery_error = GetLastError();

    if (start_now) {
        diag.step = L"StartServiceW";
        if (!StartServiceW(svc.h, 0, nullptr)) {
            const DWORD err = GetLastError();
            // A disabled service is an administrator opt-out, not a failed upgrade.
            if (err == ERROR_SERVICE_DISABLED) {
                diag.step = L"disabled_by_admin";
                return ERROR_SUCCESS;
            }
            if (err != ERROR_SERVICE_ALREADY_RUNNING) return err;
        }
        for (int i = 0; i < 40; ++i) {
            SERVICE_STATUS_PROCESS status{};
            DWORD needed = 0;
            diag.step = L"QueryServiceStatusEx";
            if (!QueryServiceStatusEx(svc.h, SC_STATUS_PROCESS_INFO,
                                      reinterpret_cast<BYTE*>(&status), sizeof(status), &needed))
                return GetLastError();
            diag.state = status.dwCurrentState;
            diag.win32_exit = status.dwWin32ExitCode;
            diag.service_exit = status.dwServiceSpecificExitCode;
            if (status.dwCurrentState == SERVICE_RUNNING) {
                running_out = true;
                diag.step = L"running";
                return ERROR_SUCCESS;
            }
            if (status.dwCurrentState == SERVICE_STOPPED) {
                diag.step = L"stopped_during_start";
                return status.dwWin32ExitCode ? status.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
            }
            Sleep(100);
        }
        diag.step = L"start_timeout";
        return ERROR_SERVICE_REQUEST_TIMEOUT;
    }
    diag.step = L"configured_without_start";
    return ERROR_SUCCESS;
}

std::wstring DescribeBridgeProvisionSteps(const BridgeStageResult& result) {
    const auto& b = result.broker;
    return std::wstring(L" step=") + result.step + L" broker_step=" + b.step +
        L" broker_state=" + std::to_wstring(b.state) +
        L" broker_win32_exit=" + std::to_wstring(b.win32_exit) +
        L" broker_service_exit=" + std::to_wstring(b.service_exit) +
        L" broker_description_error=" + std::to_wstring(b.description_error) +
        L" broker_recovery_error=" + std::to_wstring(b.recovery_error);
}

BridgeStageResult ProvisionDialogBridge(const BridgeStageRequest& request) noexcept {
    BridgeStageResult out{};
    try {
        out.bridge_root = paths::CommonDialogBridgeRoot(request.bridge_root_override);
        if (out.bridge_root.empty()) {
            out.error = ERROR_PATH_NOT_FOUND;
            return out;
        }

        out.step = L"prepare_bridge_root";
        // 1. Create (and optionally harden DACL with ALL APPLICATION PACKAGES read+execute).
        if (request.harden_dacl) {
            const DWORD dir_err = paths::EnsureProtectedBridgeDirectory(out.bridge_root, true);
            if (dir_err != ERROR_SUCCESS) {
                out.error = dir_err;
                return out;
            }
        } else {
            std::error_code ec;
            fs::create_directories(out.bridge_root, ec);
            if (ec) {
                out.error = ERROR_PATH_NOT_FOUND;
                return out;
            }
        }

        const std::wstring versions_root = out.bridge_root + L"\\v";
        {
            std::error_code ec;
            fs::create_directories(versions_root, ec);
        }

        // Preserve previous active pointer to advance generation monotonically and retain previous Core dir.
        paths::ActiveBridgePointer prev{};
        const DWORD previous_error = paths::ReadActiveBridgePointer(out.bridge_root, prev);
        if (request.core_only && (previous_error || prev.disabled ||
            (!request.allow_host_update && (prev.install_root != request.app_dir || prev.host_exe != request.host_exe)) ||
            prev.generation == UINT64_MAX)) {
            out.error = previous_error ? previous_error : ERROR_INVALID_DATA;
            return out;
        }

        out.step = L"stage_fixed_components";
        // 2. Stage fixed-path Stub DLLs, Broker, Inject32, Overlay (stopping Broker first if updating it).
        const auto find = [&](const wchar_t* name) {
            return request.core_only ? std::wstring{} : FindSourceFile(request.stage_source_dir, request.app_dir, name);
        };
        const auto src_stub64 = find(paths::kStubDllName64);
        const auto src_stub32 = find(paths::kStubDllName32);
        const auto src_core64 = request.core_source_x64.empty() ? find(paths::kCoreDllName64) : request.core_source_x64;
        const auto src_core32 = request.core_source_x86.empty() ? find(paths::kCoreDllName32) : request.core_source_x86;
        const auto src_broker = find(paths::kBrokerExeName);
        const auto src_inj32 = find(paths::kInject32ExeName);
        const auto src_overlay = find(paths::kOverlayExeName);

        if (request.configure_service && !src_broker.empty()) {
            StopService(kDialogBrokerServiceName, 10000);
        }

        auto stage_fixed = [&](const std::wstring& src, const wchar_t* name, bool& flag) -> DWORD {
            if (src.empty()) return ERROR_SUCCESS;
            const DWORD err = StageFileSafe(src, out.bridge_root + L"\\" + name);
            if (err == ERROR_SUCCESS) flag = true;
            return err;
        };

        if (DWORD err = stage_fixed(src_stub64, paths::kStubDllName64, out.stub64_staged)) { out.error = err; return out; }
        if (DWORD err = stage_fixed(src_stub32, paths::kStubDllName32, out.stub32_staged)) { out.error = err; return out; }
        if (DWORD err = stage_fixed(src_broker, paths::kBrokerExeName, out.broker_staged)) { out.error = err; return out; }
        if (DWORD err = stage_fixed(src_inj32,  paths::kInject32ExeName, out.inject32_staged)) { out.error = err; return out; }
        if (DWORD err = stage_fixed(src_overlay, paths::kOverlayExeName, out.overlay_staged)) { out.error = err; return out; }

        // 3. Stage hash-addressed versioned Core DLLs under v\<sha256>\ for zero-restart hot switching.
        paths::ActiveBridgePointer next{};
        next.schema = 1;
        next.generation = prev.generation + 1;
        next.disabled = request.core_only ? prev.disabled : false;
        next.install_root = request.app_dir;
        next.host_exe = !request.host_exe.empty() ? request.host_exe
                        : (!request.app_dir.empty() ? request.app_dir + L"\\pulse.exe" : L"");

        auto stage_core = [&](const std::wstring& source, const wchar_t* name,
                              const std::wstring& helper, const std::wstring& previous_dir,
                              const std::string& previous_digest, std::wstring& out_dir,
                              std::string& out_digest, std::string& helper_digest, bool& flag, bool& helper_flag) -> DWORD {
            if (source.empty() && helper.empty()) return ERROR_SUCCESS;
            const auto src = source.empty() ? previous_dir + L"\\" + name : source;
            if (source.empty() && (previous_dir.empty() || previous_digest.size() != 64)) return ERROR_FILE_NOT_FOUND;
            const auto sha = Sha256FileHex(src);
            if (sha.size() != 64) return ERROR_READ_FAULT;
            if (source.empty() && sha != previous_digest) return ERROR_CRC;
            const auto helper_sha = helper.empty() ? std::string{} : Sha256FileHex(helper);
            if (!helper.empty() && helper_sha.size() != 64) return ERROR_READ_FAULT;
            const auto identity = helper.empty() ? sha.substr(0, 16) : PairDigest(sha, helper_sha);
            if (identity.empty()) return ERROR_READ_FAULT;
            const std::wstring ver_dir = versions_root + L"\\" + AsciiToWide(identity);
            std::error_code ec;
            fs::create_directories(ver_dir, ec);
            if (ec) return ERROR_CANNOT_MAKE;
            if (request.harden_dacl) {
                const DWORD error = paths::EnsureProtectedBridgeDirectory(ver_dir, true);
                if (error) return error;
            }
            const DWORD err = StageImmutableVerified(src, ver_dir + L"\\" + name, sha);
            if (err != ERROR_SUCCESS) return err;
            if (!helper.empty()) {
                const DWORD error = StageImmutableVerified(helper, ver_dir + L"\\" + paths::kExplorerBridgeExeName, helper_sha);
                if (error) return error;
                helper_flag = true;
            }
            out_dir = ver_dir;
            out_digest = sha;
            helper_digest = helper_sha;
            flag = true;
            return ERROR_SUCCESS;
        };

        out.step = L"stage_core_x64";
        if (DWORD err = stage_core(src_core64, paths::kCoreDllName64, request.explorer_bridge_source_x64,
                prev.core_dir_x64, prev.core_digest_x64, next.core_dir_x64, next.core_digest_x64,
                next.explorer_bridge_sha256_x64, out.core64_staged, out.explorer_bridge64_staged)) {
            out.error = err;
            return out;
        }
        out.step = L"stage_core_x86";
        if (DWORD err = stage_core(src_core32, paths::kCoreDllName32, request.explorer_bridge_source_x86,
                prev.core_dir_x86, prev.core_digest_x86, next.core_dir_x86, next.core_digest_x86,
                next.explorer_bridge_sha256_x86, out.core32_staged, out.explorer_bridge32_staged)) {
            out.error = err;
            return out;
        }

        // Keep previous Core pointers if one arch wasn't supplied in a partial update.
        if (next.core_dir_x64.empty()) {
            next.core_dir_x64 = prev.core_dir_x64;
            next.core_digest_x64 = prev.core_digest_x64;
            next.explorer_bridge_sha256_x64 = prev.explorer_bridge_sha256_x64;
        }
        if (next.core_dir_x86.empty()) {
            next.core_dir_x86 = prev.core_dir_x86;
            next.core_digest_x86 = prev.core_digest_x86;
            next.explorer_bridge_sha256_x86 = prev.explorer_bridge_sha256_x86;
        }

        out.core_dir_x64 = next.core_dir_x64;
        out.core_dir_x86 = next.core_dir_x86;
        out.generation = next.generation;

        out.step = L"publish_active_pointer";
        // 4. Atomically publish active-bridge.json (triggers live Stub hot-switch & Broker state refresh).
        if (out.core64_staged || out.core32_staged || !next.core_dir_x64.empty() || !next.core_dir_x86.empty()) {
            const DWORD ptr_err = paths::WriteActiveBridgePointer(out.bridge_root, next);
            if (ptr_err != ERROR_SUCCESS) {
                out.error = ptr_err;
                return out;
            }
        }

        // Clean up retired Core versions older than current + previous and unlocked .old./.new. files.
        if (!request.core_only) {
            PruneObsoleteCoreVersions(versions_root, next.core_dir_x64, next.core_dir_x86,
                                      prev.core_dir_x64, prev.core_dir_x86);
            PruneStaleBridgeArtifacts(out.bridge_root);
        }

        // 5. Optional HKLM COM Stub registration (explicit opt-in with full backup).
        if (request.register_hklm_com && !request.core_only) {
            if (out.stub64_staged) {
                dialog_com_hklm::RegisterStub(out.bridge_root + L"\\" + paths::kStubDllName64, false);
            }
            if (out.stub32_staged) {
                dialog_com_hklm::RegisterStub(out.bridge_root + L"\\" + paths::kStubDllName32, true);
            }
        }

        out.step = L"configure_broker";
        // 6. Install / update / start PulseDialogBroker SYSTEM service when staged.
        if (request.configure_service && out.broker_staged) {
            const DWORD svc_err = InstallOrUpdateDialogBrokerService(
                out.bridge_root + L"\\" + paths::kBrokerExeName, request.start_service, out.service_running, &out.broker);
            if (svc_err != ERROR_SUCCESS) {
                out.error = svc_err;
                return out;
            }
            out.service_configured = true;
        }

        out.step = L"complete";
        return out;
    } catch (...) {
        out.error = ERROR_GEN_FAILURE;
        return out;
    }
}

DialogBridgeMaintenanceLock::DialogBridgeMaintenanceLock(DWORD timeout_ms) noexcept {
    // Global: runs from different sessions (fast user switching) share the bridge.
    mutex_ = CreateMutexW(nullptr, FALSE, L"Global\\PulseDialogBridgeMaintenance");
    if (!mutex_) {
        error = GetLastError();
        return;
    }
    const DWORD wait = WaitForSingleObject(mutex_, timeout_ms);
    // An abandoned lock means the previous holder died; the state it left is what
    // every step here already copes with, so carry on.
    held_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    error = held_ ? ERROR_SUCCESS : (wait == WAIT_TIMEOUT ? WAIT_TIMEOUT : GetLastError());
}

DialogBridgeMaintenanceLock::~DialogBridgeMaintenanceLock() {
    if (held_) ReleaseMutex(mutex_);
    if (mutex_) CloseHandle(mutex_);
}

bool AnyUserDialogTakeoverEnabled(HKEY users_root) noexcept {
    try {
        for (DWORD index = 0;; ++index) {
            wchar_t name[256]{};
            DWORD length = static_cast<DWORD>(std::size(name));
            const LONG rc = RegEnumKeyExW(users_root, index, name, &length, nullptr, nullptr, nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS) return false;
            if (rc != ERROR_SUCCESS) continue;
            const std::wstring user(name, length);
            // <sid>_Classes is the same user's class hive, not another user.
            if (user.size() > 8 && _wcsicmp(user.c_str() + user.size() - 8, L"_Classes") == 0) continue;
            for (const wchar_t* config : {L"\\Software\\Pulse\\DialogAuto", L"\\Software\\Pulse\\DialogAuto32"}) {
                DWORD enabled = 0, bytes = sizeof(enabled), type = 0;
                const std::wstring path = user + config;
                if (RegGetValueW(users_root, path.c_str(), L"Enabled", RRF_RT_REG_DWORD, &type, &enabled, &bytes) ==
                        ERROR_SUCCESS && enabled == 1) {
                    return true;
                }
            }
        }
    } catch (...) {
        // Unsure means keep: removing the bridge under a user who still has
        // takeover on breaks their dialogs, keeping it costs nothing.
        return true;
    }
}

DWORD WriteDialogBridgeOptInMarker(const std::wstring& bridge_root_override) noexcept {
    try {
        const std::wstring root = paths::CommonDialogBridgeRoot(bridge_root_override);
        if (root.empty()) return ERROR_PATH_NOT_FOUND;
        const std::wstring marker = root + L"\\" + kDialogBridgeOptInMarker;
        const HANDLE file = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return GetLastError();
        CloseHandle(file);
        return ERROR_SUCCESS;
    } catch (...) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
}

bool DialogBridgeOptInMarkerPresent(const std::wstring& bridge_root_override) noexcept {
    try {
        const std::wstring root = paths::CommonDialogBridgeRoot(bridge_root_override);
        return !root.empty() && ExistsFile(root + L"\\" + kDialogBridgeOptInMarker);
    } catch (...) {
        return false;
    }
}

DWORD DisableAndRemoveDialogBridge(const std::wstring& app_dir_filter,
                                   const std::wstring& bridge_root_override) noexcept {
    try {
        const std::wstring root = paths::CommonDialogBridgeRoot(bridge_root_override);
        if (root.empty()) return ERROR_SUCCESS;

        if (!app_dir_filter.empty()) {
            paths::ActiveBridgePointer ptr{};
            if (paths::ReadActiveBridgePointer(root, ptr) == ERROR_SUCCESS &&
                !ptr.install_root.empty() &&
                CompareStringOrdinal(ptr.install_root.c_str(), -1, app_dir_filter.c_str(), -1, TRUE) != CSTR_EQUAL) {
                return ERROR_SUCCESS;
            }
        }

        if (bridge_root_override.empty()) {
            dialog_com_hklm::RestoreBackup(false);
            dialog_com_hklm::RestoreBackup(true);
            StopService(kDialogBrokerServiceName, 15000);
            DeleteOwnedService(kDialogBrokerServiceName, root);
        }

        std::error_code ec;
        if (!fs::exists(root, ec)) return ERROR_SUCCESS;

        // Publish disabled pointer before unlinking files so any loaded Stub immediately stands down.
        {
            const std::string disabled_json = "{\"schema\":1,\"disabled\":true}\n";
            const std::wstring tmp = root + L"\\" + paths::kActivePointerFile + L".disable.tmp";
            const std::wstring dst = root + L"\\" + paths::kActivePointerFile;
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                const bool ok = WriteFile(h, disabled_json.data(), static_cast<DWORD>(disabled_json.size()), &written, nullptr) &&
                                written == disabled_json.size();
                FlushFileBuffers(h);
                CloseHandle(h);
                if (!ok || !MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                    DeleteFileW(tmp.c_str());
                }
            }
        }

        // Best-effort removal of unlocked binaries and versioned subdirectories (no reboot rename queue).
        std::vector<fs::path> dirs;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            const fs::path p = it->path();
            if (it->is_directory(ec)) {
                dirs.push_back(p);
            } else {
                if (_wcsicmp(p.filename().c_str(), paths::kActivePointerFile) == 0) continue;
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(p.c_str());
            }
        }
        std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) {
            return a.native().size() > b.native().size();
        });
        for (const auto& d : dirs) {
            RemoveDirectoryW(d.c_str());
        }
        // If every binary is gone, remove active-bridge.json and the empty root too.
        bool any_remaining = false;
        ec.clear();
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (_wcsicmp(entry.path().filename().c_str(), paths::kActivePointerFile) != 0) {
                any_remaining = true;
                break;
            }
        }
        if (!any_remaining) {
            const std::wstring ptr_file = root + L"\\" + paths::kActivePointerFile;
            SetFileAttributesW(ptr_file.c_str(), FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(ptr_file.c_str());
            RemoveDirectoryW(root.c_str());
            const fs::path parent = fs::path(root).parent_path();
            if (_wcsicmp(parent.filename().c_str(), L"Pulse") == 0) {
                RemoveDirectoryW(parent.c_str());
            }
        }
        return ERROR_SUCCESS;
    } catch (...) {
        return ERROR_GEN_FAILURE;
    }
}

} // namespace pulse::setup
