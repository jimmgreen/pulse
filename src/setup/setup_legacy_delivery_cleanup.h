#pragma once
#include <windows.h>
#include <string>

namespace pulse::setup {
struct LegacyCleanupReport {
    unsigned removed = 0, retained = 0, retryable = 0;
    DWORD error = ERROR_SUCCESS;
};
// Current desktop user only. Never runs elevated or accepts a cache path from a caller.
LegacyCleanupReport CleanupLegacyDeliveriesForCurrentUser(const std::wstring& installed_app) noexcept;
}
