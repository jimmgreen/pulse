#pragma once

#include "../common/takeover_exclusions.h"
#include <exception>

namespace pulse::dialog_broker {

// Read the existing per-user policy, never a union of users' settings in the
// machine-wide state page. A service must not read a user-selected path as SYSTEM.
inline bool UserExcludesDialogs(HANDLE user, std::wstring_view image) noexcept {
    if (!user || image.empty()) return true;
    if (takeover_exclusions::RequiresNativeDialogs(image) ||
        takeover_exclusions::IsBuiltInSecuritySoftware(image)) return true;

    PWSTR local = nullptr;
    const HRESULT hr = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DONT_VERIFY, user, &local);
    bool excluded = true;
    if (SUCCEEDED(hr) && local && *local && ImpersonateLoggedOnUser(user)) {
        excluded = takeover_exclusions::ExcludedInProfile(local, image);
        // A worker must never continue processing other requests under this identity.
        if (!RevertToSelf()) std::terminate();
    }
    CoTaskMemFree(local);
    return excluded;
}

} // namespace pulse::dialog_broker
