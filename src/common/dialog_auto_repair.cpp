#include "dialog_auto_repair.h"
#include "dialog_auto_ownership.h"
#include "dialog_admin_trust.h"
#include "dialog_bridge_paths.h"
#include "dialog_legacy_delivery.h"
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
    return a.size() == b.size() && a.size() < 32768 && CompareStringOrdinal(a.c_str(),
        static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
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
    if (!api.inspect) return RebindActiveRegistration(arch, old_path, stub);
    return api.rebind_active ? api.rebind_active(arch, old_path, stub) : ERROR_INVALID_PARAMETER;
}
DWORD RebindVerifiedDelivery(const std::wstring& local, const std::wstring& common,
    const InstalledDialogDll& installed, const Status& status, const RegistrationApi& api) {
    const auto* stub = StubDllNameFor(installed.architecture);
    if (common.empty() || !stub || !SamePath(installed.dll_path, common + L"\\" + stub)) return ERROR_BAD_PATHNAME;
    if (const DWORD e = dialog_admin::VerifyProtectedPath(installed.dll_path, false)) return e;
    dialog_bundle::BundleLease lease;
    DWORD e = ERROR_INVALID_DATA;
    if (!TryLeaseLegacyDelivery(local, installed.architecture, status.dll_path, lease, &e)) return e;
    return MoveDeliveryToStub(api, installed.architecture, status.dll_path, installed.dll_path);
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
            api.enable_if_disabled_for || api.enable_if_retired_disabled_for || api.rebind_active)) {
            result.error = ERROR_INVALID_PARAMETER; return result;
        }
        const auto root = Root(install_root);
        const auto local = LocalAppData();
        std::vector<RegistrationTarget> stale, targets;
        unsigned retired = 0;
        for (const auto& installed : current) {
            if (installed.dll_path.empty()) { ++result.skipped; continue; }
            const auto status = InspectWith(api, installed.architecture);
            if (status.error || status.conflict || status.dll_path.empty() ||
                SamePath(status.dll_path, installed.dll_path)) { ++result.skipped; continue; }
            if (!status.enabled) {
                // COM loads the overrides whether or not the journal says Enabled, so
                // cleaning up their version would break every non-injected dialog.
                if (!status.registered ||
                    !IsOwnedDialogAutoDll(root, true, installed.architecture, status.dll_path)) { ++result.skipped; continue; }
                stale.push_back({installed.architecture, status.dll_path});
                ++retired;
                continue;
            }
            if (InLegacyDeliveryTree(local, status.dll_path)) {
                const auto common = dialog_bridge_paths::CommonDialogBridgeRoot();
                const auto* stub_name = StubDllNameFor(installed.architecture);
                if (common.empty() || !stub_name || !SamePath(installed.dll_path, common + L"\\" + stub_name) ||
                    !InNamedLegacyDelivery(local, status.dll_path)) {
                    ++result.skipped; continue;
                }
                if (const DWORD e = RebindVerifiedDelivery(local, common, installed, status, api)) {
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
        if (stale.empty()) return result;
        // Same sequence as the settings page: disable the old path, then enable
        // the new one only if the journal still names that old path. A failed
        // enable rolls back to disabled, so a retired override stays removed.
        const auto disabled = ExecuteRegistrationChange(stale, false, api);
        if (disabled.error) {
            result.error = disabled.error;
            result.rollback_error = disabled.rollback_error;
            return result;
        }
        result.retired = retired;
        if (targets.empty()) return result;
        const auto enabled = ExecuteRegistrationChange(targets, true, api);
        result.error = enabled.error;
        result.rollback_error = enabled.rollback_error;
        if (!enabled.error) result.rebound += static_cast<unsigned>(targets.size());
    } catch (...) {
        result.error = ERROR_NOT_ENOUGH_MEMORY;
    }
    return result;
}

RebindResult RebindLegacyDeliveriesForCurrentUser(const std::wstring& install_root) noexcept {
    RebindResult result;
    try {
        const auto local = LocalAppData(), common = dialog_bridge_paths::CommonDialogBridgeRoot();
        if (local.empty() || common.empty()) { result.error = ERROR_PATH_NOT_FOUND; return result; }
        // The install root is only an identity, not a source of executable paths.
        // Compare it to the machine-protected pointer rather than trusting an
        // environment variable or requiring a custom install volume to be C:.
        bool verified_root = false;
        for (const auto arch : {Architecture::X64, Architecture::X86}) {
            const auto status = Inspect(arch);
            if (arch == Architecture::X64 && status.error == ERROR_NOT_SUPPORTED) {
                ++result.skipped; continue;  // native x86 has no x64 view
            }
            if (status.error) { result.error = status.error; return result; }
            if (!InNamedLegacyDelivery(local, status.dll_path)) { ++result.skipped; continue; }
            if (status.conflict) { result.error = ERROR_ALREADY_EXISTS; return result; }
            if (!status.enabled) { ++result.skipped; continue; }
            if (!verified_root) {
                const auto file = common + L"\\" + dialog_bridge_paths::kActivePointerFile;
                dialog_bridge_paths::ActiveBridgePointer active;
                if ((result.error = dialog_admin::VerifyProtectedPath(file, false)) ||
                    (result.error = dialog_bridge_paths::ReadActiveBridgePointer(common, active))) return result;
                if (active.disabled || !active.generation || active.install_root.empty() || install_root.empty() ||
                    !SamePath(active.install_root, install_root)) {
                    result.error = ERROR_REVISION_MISMATCH; return result;
                }
                verified_root = true;
            }
            const InstalledDialogDll target{arch, common + L"\\" + StubDllNameFor(arch)};
            if ((result.error = RebindVerifiedDelivery(local, common, target, status, {}))) return result;
            ++result.rebound;
        }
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
            if (!(status.enabled || status.registered) || !name ||
                path.size() != bridge.size() + 65 + wcslen(name) ||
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
