#pragma once
#include "../../../sdk/native/include/pulse/abi.h"

namespace pulse::extensions {
// Catalog and DLL gates are directional. Never use 0 as a wildcard.
// Preview 3 is the only legacy layout reviewed against the 1.0 baseline.
inline constexpr int kLastCompatiblePreview = 3;

constexpr bool AcceptsNativeSdk(int host, int plugin) noexcept {
    return host >= 0 && host <= 99 &&
        (plugin == host || (host == 0 && plugin == kLastCompatiblePreview));
}
} // namespace pulse::extensions
