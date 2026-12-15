// Terminal policy for portable namespace items. Only inspect the identifiers
// already held by the UI: resolving a PIDL can block on a disconnected phone.
#pragma once
#include "ops_manager.h"
#include "../fs/device_path.h"
#include <oleidl.h>
#include <cwchar>
#include <iterator>

namespace pulse::ops {

inline bool PortableTransferEndpoint(const std::wstring& path) {
    // UI locations use pulse:device:, queued requests use ::pidl: or a Shell
    // parsing name. Neither carries a verified filesystem identity.
    constexpr size_t prefix = std::size(fs::kDevicePathPrefix) - 1;
    return IsShellItemId(path) || (path.size() >= prefix &&
        _wcsnicmp(path.c_str(), fs::kDevicePathPrefix, prefix) == 0);
}

inline bool PreservePortableSource(const std::vector<std::wstring>& sources,
                                   const std::wstring& destination) {
    if (destination.empty() || PortableTransferEndpoint(destination)) return false;
    // A batch has one result/effect. Never let a local first item mask a
    // later namespace item and advertise a move of the whole selection.
    for (const auto& source : sources)
        if (PortableTransferEndpoint(source)) return true;
    return false;
}

inline DWORD PortableDropEffect(DWORD requested, DWORD allowed,
                                const std::vector<std::wstring>& sources,
                                const std::wstring& destination) {
    if (!(requested & (DROPEFFECT_COPY | DROPEFFECT_MOVE)) ||
        !PreservePortableSource(sources, destination)) return requested;
    // A foreign source can delete its originals on a MOVE result. If COPY
    // was not offered, reject the drop rather than claiming a move.
    return (allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
}

} // namespace pulse::ops
