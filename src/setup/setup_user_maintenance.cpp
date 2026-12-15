#include "../common/dialog_bundle.h"
#include "../common/dialog_auto_repair.h"
#include "../common/legacy_delivery_maintenance.h"
#include "setup_common.h"
#include "setup_legacy_delivery_cleanup.h"

#include <filesystem>

namespace {
namespace fs = std::filesystem;
namespace maintenance = pulse::legacy_delivery_maintenance;

// The real installer writes this machine entry. A portable tree, extracted
// package, development build or /PULSETEST installation is not authorization.
bool CommittedRuntime(const std::wstring& runtime) {
    std::wstring location(runtime.size() + 1, L'\0');
    DWORD bytes = static_cast<DWORD>(location.size() * sizeof(wchar_t));
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, pulse::setup::kUninstallKey, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key)) return false;
    const auto status = RegGetValueW(key, nullptr, maintenance::kReceipt, RRF_RT_REG_SZ, nullptr, location.data(), &bytes);
    RegCloseKey(key);
    if (status) return false;
    return bytes == location.size() * sizeof(wchar_t) && _wcsicmp(location.c_str(), runtime.c_str()) == 0;
}

template<class Rebind, class Clean>
int MaintainRuntime(const std::wstring& image, bool force, Rebind rebind, Clean clean) {
    const fs::path self(image), runtime = self.parent_path(), family = runtime.parent_path();
    if (self.filename() != maintenance::kHelper || family.filename() != L"AppRuntime") return ERROR_BAD_PATHNAME;
    const auto root = family.parent_path().wstring();
    if (!CommittedRuntime(runtime.native())) return ERROR_NOT_FOUND;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\Pulse.LegacyDeliveryMaintenance.V1");
    if (!mutex) return GetLastError();
    struct Close { HANDLE h; ~Close() { CloseHandle(h); } } close{mutex};
    const auto wait = WaitForSingleObject(mutex, 0);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) return ERROR_BUSY;
    struct Unlock { HANDLE h; ~Unlock() { ReleaseMutex(h); } } unlock{mutex};
    if (!force && !maintenance::Due(maintenance::StateFor(runtime.native()), false)) return ERROR_SUCCESS;
    pulse::dialog_bundle::BundleLease current;
    const auto error = pulse::dialog_bundle::ResolveStartupBundle(root, current);
    if (error) return error;
    // An already running older Pulse may retry after an upgrade or downgrade.
    // Only the currently selected immutable runtime can do the housekeeping.
    if (_wcsicmp(runtime.c_str(), current.Directory().c_str()) != 0 || !CommittedRuntime(runtime.native()))
        return ERROR_REVISION_MISMATCH;
    // OTS elevation may have migrated a different HKCU. A failed registration
    // transaction must not be followed by any deletion in the desktop profile.
    const auto rebound = rebind(root);
    if (rebound.error || rebound.rollback_error) {
        const DWORD cause = rebound.rollback_error ? rebound.rollback_error : rebound.error;
        const bool transient = !rebound.rollback_error && (cause == ERROR_SHARING_VIOLATION ||
            cause == ERROR_LOCK_VIOLATION || cause == ERROR_BUSY || cause == ERROR_RETRY);
        const auto saved = maintenance::SetSettled(runtime.native(), !transient);
        return saved ? saved : cause;
    }
    const auto report = clean(root);
    const auto saved = maintenance::SetSettled(runtime.native(), report.retryable == 0);
    return saved ? saved : report.error;
}
}

#ifndef PULSE_USER_MAINTENANCE_TEST
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int) {
    try {
        const bool after_install = wcscmp(args, L"--after-install") == 0;
        if (!after_install && wcscmp(args, L"--retry") != 0) return ERROR_INVALID_PARAMETER;
        if (!maintenance::MediumToken()) return ERROR_ACCESS_DENIED;
        std::wstring image(32768, L'\0');
        const auto n = GetModuleFileNameW(nullptr, image.data(), static_cast<DWORD>(image.size()));
        if (!n || n >= image.size()) return ERROR_BAD_PATHNAME;
        image.resize(n);
        return MaintainRuntime(image, after_install,
            [](const std::wstring& root) { return pulse::dialog_auto::RebindLegacyDeliveriesForCurrentUser(root); },
            pulse::setup::CleanupLegacyDeliveriesForCurrentUser);
    } catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}
#endif
