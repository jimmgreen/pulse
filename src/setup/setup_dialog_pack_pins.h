#pragma once

#include <string>

namespace pulse::setup {

// "name=sha256,..." for every file of the dialog takeover pack this build of
// setup ships with, taken from the catalog compiled in at build time. Installed
// copies (uninstall.exe) live under Program Files, so unlike anything on the
// command line these hashes cannot be chosen by the unprivileged caller.
// Empty when the build has no catalog or the catalog lacks a file provisioning
// cannot do without; callers treat that as a hard failure.
std::wstring CompiledDialogPackPins();

} // namespace pulse::setup
