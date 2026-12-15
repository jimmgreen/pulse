#pragma once
#include "setup_strings.h"

#include <string>
#include <string_view>

namespace pulse::setup {

// A setup exit code is shared by many stages. Keep the failing operation and
// the raw diagnostic separate from the localized instructions.
enum class InstallIssue {
    General, Location, Scope, Maintenance, Package, Extract, Write, Version, Running,
    Locked, Replace, Index, Explorer, Register, Move
};

struct InstallGuidance {
    std::wstring title, status, file, first, second;
    std::wstring Message(Lang lang, const std::wstring& log_path) const;
};

InstallGuidance DescribeInstallError(Lang lang, bool upgrade, int exit_code, InstallIssue issue,
                                      std::wstring_view diagnostic);

}  // namespace pulse::setup
