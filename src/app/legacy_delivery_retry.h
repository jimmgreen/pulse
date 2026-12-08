#pragma once
#include "../common/app_runtime_paths.h"
#include "../common/legacy_delivery_maintenance.h"
#include <atomic>

namespace pulse::app {
// Runs on the idle I/O worker, never during first paint. The common no-work
// path reads a single value. Neither the registry nor arguments supply a path.
inline constexpr UINT_PTR kLegacyDeliveryTimer = 0x4C444D31; // 'LDM1'
inline constexpr UINT kLegacyDeliveryIntervalMs = 5 * 60 * 1000;
inline std::atomic_bool watch_legacy_delivery{true};

inline bool RetryLegacyDeliveryMaintenance(bool busy_only) {
    namespace maintenance = legacy_delivery_maintenance;
    if (!maintenance::MediumToken()) return false;
    const auto runtime = app_runtime_paths::RuntimeDirectory();
    if (runtime.empty() || runtime == app_runtime_paths::InstallRoot() ||
        !maintenance::Due(maintenance::StateFor(runtime), busy_only)) return false;
    const auto helper = runtime + L"\\" + maintenance::kHelper;
    const DWORD attributes = GetFileAttributesW(helper.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) return false;
    auto command = L"\"" + helper + L"\" --retry";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, runtime.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}
}
