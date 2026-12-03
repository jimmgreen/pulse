#include "dialog_auto_repair.h"
#include "dialog_auto_ownership.h"
#include "dialog_admin_trust.h"
#include "dialog_bridge_paths.h"
#include "dialog_legacy_delivery.h"
#include "dialog_registration_mutex.h"
#include <shlobj.h>
#include <cwctype>
#include <cstring>
#include <string_view>

namespace pulse::dialog_auto {
namespace {
Status InspectWith(const RegistrationApi& api, Architecture architecture) {
    return api.inspect ? api.inspect(architecture) : Inspect(architecture);
}
bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}
std::wstring Root(std::wstring root) {
    while (root.size() > 3 && root.back() == L'\\') root.pop_back();
    return root;
}
bool ContainsAscii(const std::string& haystack, std::string_view needle) noexcept {
    return haystack.find(needle) != std::string::npos;
}
bool ContainsUtf16Le(const std::string& haystack, std::wstring_view needle) noexcept {
    if (needle.empty()) return true;
    const size_t bytes = needle.size() * sizeof(wchar_t);
    if (haystack.size() < bytes) return false;
    const auto* raw = reinterpret_cast<const char*>(needle.data());
    return haystack.find(raw, 0, bytes) != std::string::npos;
}
std::wstring LocalAppData() {
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)) || !local) return {};
    std::wstring path(local);
    CoTaskMemFree(local);
    return Root(std::move(path));
}
DWORD MoveDeliveryToStub(const RegistrationApi& api, Architecture arch,
    const std::wstring& old_path, const std::wstring& stub) {
    if (api.inspect && (!api.disable_for || !api.enable_if_disabled_for)) return ERROR_INVALID_PARAMETER;
    struct Lock {
        HANDLE handle = CreateRegistrationMutex();
        bool locked = false;
        ~Lock() { if (locked) ReleaseMutex(handle); if (handle) CloseHandle(handle); }
    } lock;
    if (!lock.handle) return GetLastError();
    const DWORD wait = WaitForSingleObject(lock.handle, 30000);
    lock.locked = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    if (!lock.locked) return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
    const auto state = InspectWith(api, arch);
    if (state.error) return state.error;
    if (!state.enabled || state.conflict || !SamePath(state.dll_path, old_path)) return ERROR_REVISION_MISMATCH;
    // Only the protected stub is ever enabled, including on failure. Re-enabling
    // the old user-writable path would reintroduce it after the lease is dropped.
    const DWORD disabled = api.inspect ? api.disable_for(arch, old_path) : DisableFor(arch, old_path);
    if (disabled) return disabled;
    const DWORD enabled = api.inspect ? api.enable_if_disabled_for(arch, old_path, stub) : EnableIfDisabledFor(arch, old_path, stub);
    if (enabled) return enabled;
    const auto after = InspectWith(api, arch);
    if (after.error) return after.error;
    return after.enabled && !after.conflict && SamePath(after.dll_path, stub) ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}
bool IsNonReparseDirectory(const std::wstring& path) noexcept {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES &&
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}
}

RebindResult RebindStaleRegistration(const std::wstring& install_root,
    const std::vector<InstalledDialogDll>& current, const RegistrationApi& api) noexcept {
    RebindResult result;
    try {
        if (!api.inspect && (api.enable || api.disable_for || api.enable_if_unclaimed ||
            api.enable_if_disabled_for || api.enable_if_retired_disabled_for)) {
            result.error = ERROR_INVALID_PARAMETER; return result;
        }
        const auto root = Root(install_root);
        const auto local = LocalAppData();
        std::vector<RegistrationTarget> stale, targets;
        for (const auto& installed : current) {
            if (installed.dll_path.empty()) { ++result.skipped; continue; }
            const auto status = InspectWith(api, installed.architecture);
            if (status.error || status.conflict || !status.enabled || status.dll_path.empty() ||
                SamePath(status.dll_path, installed.dll_path)) { ++result.skipped; continue; }
            if (InLegacyDeliveryTree(local, status.dll_path)) {
                const auto common = dialog_bridge_paths::CommonDialogBridgeRoot();
                const auto* stub_name = StubDllNameFor(installed.architecture);
                dialog_bundle::BundleLease lease;
                if (common.empty() || !stub_name || !SamePath(installed.dll_path, common + L"\\" + stub_name) ||
                    dialog_admin::VerifyProtectedPath(installed.dll_path, false) != ERROR_SUCCESS ||
                    !TryLeaseLegacyDelivery(local, installed.architecture, status.dll_path, lease)) {
                    ++result.skipped; continue;
                }
                if (const DWORD e = MoveDeliveryToStub(api, installed.architecture, status.dll_path, installed.dll_path)) {
                    result.error = e; return result;
                }
                ++result.rebound;
                continue;
            }
            // Owned: this root's DialogBridge\<digest>\ (or legacy root/bridge) DLL. Orphaned:
            // an active Pulse registration whose directory is genuinely gone.
            if (!IsOwnedDialogAutoDll(root, true, installed.architecture, status.dll_path) &&
                !IsOrphanedMissingPulseDialogDll(installed.architecture, status)) { ++result.skipped; continue; }
            stale.push_back({installed.architecture, status.dll_path});
            targets.push_back({installed.architecture, installed.dll_path, status.dll_path});
        }
        if (targets.empty()) return result;
        // Same sequence as the settings page: disable the old path, then enable
        // the new one only if the journal still names that old path.
        const auto disabled = ExecuteRegistrationChange(stale, false, api);
        if (disabled.error) {
            result.error = disabled.error;
            result.rollback_error = disabled.rollback_error;
            return result;
        }
        const auto enabled = ExecuteRegistrationChange(targets, true, api);
        result.error = enabled.error;
        result.rollback_error = enabled.rollback_error;
        if (!enabled.error) result.rebound += static_cast<unsigned>(targets.size());
    } catch (...) {
        result.error = ERROR_NOT_ENOUGH_MEMORY;
    }
    return result;
}

std::vector<std::wstring> RegisteredBundleDigests(const std::wstring& install_root, const RegistrationApi& api) noexcept {
    std::vector<std::wstring> digests;
    try {
        const auto bridge = Root(install_root) + L"\\DialogBridge\\";
        for (const auto architecture : {Architecture::X64, Architecture::X86}) {
            const auto status = InspectWith(api, architecture);
            const wchar_t* name = DllNameFor(architecture);
            const auto& path = status.dll_path;
            if (!status.enabled || !name || path.size() != bridge.size() + 65 + wcslen(name) ||
                _wcsnicmp(path.c_str(), bridge.c_str(), bridge.size()) != 0 ||
                path[bridge.size() + 64] != L'\\' || _wcsicmp(path.c_str() + bridge.size() + 65, name) != 0) continue;
            std::wstring digest = path.substr(bridge.size(), 64);
            bool hex = true;
            for (auto& c : digest) {
                c = static_cast<wchar_t>(std::towlower(c));
                hex = hex && ((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'));
            }
            if (hex) digests.push_back(std::move(digest));
        }
    } catch (...) {
    }
    return digests;
}

PackageShadowScanResult DetectStalePackageDialogShadows(const std::wstring& packages_root) noexcept {
    PackageShadowScanResult result;
    try {
        std::wstring root = packages_root.empty() ? LocalAppData() : Root(packages_root);
        if (packages_root.empty() && !root.empty()) root += L"\\Packages";
        if (root.empty() || !IsNonReparseDirectory(root)) return result;

        WIN32_FIND_DATAW entry{};
        HANDLE search = FindFirstFileW((root + L"\\*").c_str(), &entry);
        if (search == INVALID_HANDLE_VALUE) return result;
        struct CloseSearch { HANDLE h; ~CloseSearch() { FindClose(h); } } guard{search};

        constexpr LONGLONG kMaxHiveBytes = 4 * 1024 * 1024;
        do {
            if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
                (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) continue;

            const std::wstring pkg_dir = root + L"\\" + entry.cFileName;
            const std::wstring helium_dir = pkg_dir + L"\\SystemAppData\\Helium";
            if (!IsNonReparseDirectory(helium_dir)) continue;

            const std::wstring hive_path = helium_dir + L"\\UserClasses.dat";
            HANDLE file = CreateFileW(hive_path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if (err == ERROR_SHARING_VIOLATION || err == ERROR_ACCESS_DENIED) ++result.locked_hives;
                continue;
            }
            struct CloseFile { HANDLE h; ~CloseFile() { CloseHandle(h); } } file_guard{file};
            BY_HANDLE_FILE_INFORMATION info{};
            LARGE_INTEGER size{};
            if (!GetFileInformationByHandle(file, &info) || !GetFileSizeEx(file, &size) ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
                size.QuadPart < 4096 || size.QuadPart > kMaxHiveBytes) continue;

            ++result.packages_scanned;
            std::string raw(static_cast<size_t>(size.QuadPart), '\0');
            DWORD read = 0;
            if (!ReadFile(file, raw.data(), static_cast<DWORD>(raw.size()), &read, nullptr) ||
                read < 4096 || std::memcmp(raw.data(), "regf", 4) != 0) continue;
            raw.resize(read);

            const bool has_owner = ContainsAscii(raw, "PulseDialogAutoOwner") &&
                ContainsUtf16Le(raw, L"Pulse.DialogAuto.v1");
            const bool has_legacy_dll = ContainsUtf16Le(raw, L"PulseDialogAuto64.dll") ||
                ContainsUtf16Le(raw, L"PulseDialogAuto32.dll");
            if (has_owner && has_legacy_dll) {
                ++result.stale_packages;
                if (result.sample_package.empty()) result.sample_package = entry.cFileName;
            }
        } while (FindNextFileW(search, &entry));
    } catch (...) {
    }
    return result;
}
}
