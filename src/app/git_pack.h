#pragma once

#include "content_pack.h"
#include <memory>

namespace pulse::app {

using GitPackState = ContentPackState;

const PackRelease& GitPackRelease() noexcept;
GitPackState QueryGitPackState();
bool GitPackReady();
std::wstring GitPackInstalledVersion();

// Production has no sibling DLL fallback. Keep the lease until after unloading
// the module; it pins the verified file and directories against replacement.
std::wstring LocateGitPackLibrary(std::shared_ptr<void>* lease = nullptr);
void ForgetVerifiedGitPack();

// Removes only the Git package, preserving repositories and preferences.
// An in-flight Git command must finish before the package can be removed.
bool RemoveGitPack(DWORD& error);

} // namespace pulse::app
