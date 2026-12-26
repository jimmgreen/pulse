#pragma once
#include "dialog_auto_transaction.h"
#include <string>
#include <vector>

namespace pulse::dialog_auto {
struct InstalledDialogDll {
    Architecture architecture = Architecture::X64;
    std::wstring dll_path;  // the installed root's current bundle DLL
};
struct RebindResult {
    unsigned rebound = 0;   // registrations moved to the current bundle
    unsigned retired = 0;   // registered-but-disabled overrides removed; never turned on
    unsigned skipped = 0;   // disabled without overrides, already current, foreign or conflicting
    DWORD error = ERROR_SUCCESS;
    DWORD rollback_error = ERROR_SUCCESS;
};
// The per-user registration stores an absolute bundle path. After an upgrade it
// still names the old version, and once that version is cleaned up every
// non-injected CoCreateInstance(FileOpenDialog) fails with 0x8007007E. Moves
// an enabled registration owned by this installed root (or orphaned because
// its DLL is gone) to the current bundle. The historical per-user delivery is
// separately authenticated against the recorded release manifest, and moves only
// to its protected same-architecture Common Files stub. COM still loads the
// overrides of a disabled registration, so one owned by this root is removed
// the way Disable() does; it is never turned on. Unknown live deliveries and
// conflicting registrations are left untouched.
RebindResult RebindStaleRegistration(const std::wstring& install_root,
    const std::vector<InstalledDialogDll>& current, const RegistrationApi& api = {}) noexcept;
// Medium-token maintenance after an over-the-shoulder install. Handles only
// known per-user deliveries, never other installations or orphaned journals.
RebindResult RebindLegacyDeliveriesForCurrentUser(const std::wstring& install_root) noexcept;
// DialogBridge digests that registered overrides of either architecture name
// under install_root, enabled or not: COM loads those DLLs, so version cleanup
// must keep them.
std::vector<std::wstring> RegisteredBundleDigests(const std::wstring& install_root,
    const RegistrationApi& api = {}) noexcept;

struct PackageShadowScanResult {
    unsigned packages_scanned = 0;
    unsigned stale_packages = 0;
    unsigned locked_hives = 0;
    std::wstring sample_package;
};
// Read-only scan of %LOCALAPPDATA%\Packages\*\SystemAppData\Helium\UserClasses.dat
// for legacy per-package virtualized Pulse CLSID shadows (v1.6 differencing hives
// cannot be edited via RegLoadAppKeyW; runtime CoCreateInstance hooks bypass them).
PackageShadowScanResult DetectStalePackageDialogShadows(
    const std::wstring& packages_root = {}) noexcept;
}
