#include "setup_error.h"

#include <windows.h>

namespace pulse::setup {
namespace {

std::wstring WithValue(Lang lang, Str id, const std::wstring& value) {
    std::wstring text = Text(lang, id);
    const auto pos = text.find(L"%1");
    if (pos != text.npos) text.replace(pos, 2, value);
    return text;
}

// Win32Error and the standalone payload reader return formatted diagnostics.
// Match only their delimited numeric fields, never a PID or a setup exit code.
DWORD SystemCode(std::wstring_view detail, InstallIssue issue) {
    detail = detail.substr(0, detail.find_first_of(L"\r\n"));
    const auto number = [](std::wstring_view value, std::wstring_view end) -> DWORD {
        DWORD code = 0;
        while (!value.empty() && value.front() >= L'0' && value.front() <= L'9') {
            const unsigned digit = value.front() - L'0';
            if (code > (MAXDWORD - digit) / 10) return 0;
            code = code * 10 + digit;
            value.remove_prefix(1);
        }
        return value.starts_with(end) || (value.empty() && end == L":") ? code : 0;
    };
    if (detail.starts_with(L"error ")) return number(detail.substr(6), L":");
    for (const std::wstring_view prefix : {L": error ", L"(error ", L"(Win32 "}) {
        const auto at = detail.rfind(prefix);
        if (at != detail.npos)
            return number(detail.substr(at + prefix.size()), prefix == L"(Win32 " ? L")" : L":");
    }
    if (issue == InstallIssue::Extract || issue == InstallIssue::Package) {
        const auto at = detail.rfind(L" (");
        if (at != detail.npos) return number(detail.substr(at + 2), L"):");
    }
    return 0;
}

struct Advice { Str title, first, second; };

Advice SelectAdvice(InstallIssue issue, DWORD code, std::wstring_view detail) {
    using enum InstallIssue;
    // File commit already succeeded for these cases. Do not promise rollback.
    switch (issue) {
        case Explorer: return {Str::ErrorExplorer, Str::FixLocked, Str::FixSameFolder};
        case Register: return {Str::ErrorRegister, Str::FixAdmin, Str::FixPolicy};
        case Move: return {Str::ErrorMove, Str::FixKeepBoth, Str::FixSameFolder};
        default: break;
    }
    if (detail.find(L"Rollback pending:") != detail.npos || detail.starts_with(L"Cannot restore interrupted") ||
        detail.starts_with(L"Update journal requires recovery"))
        return {Str::ErrorRecovery, Str::FixKeep, Str::FixSameFolder};
    if (issue == Index) return {Str::ErrorIndex, Str::FixIndex, Str::FixSameFolder};
    switch (code) {
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return {Str::ErrorSpace, Str::FixFreeSpace, Str::FixRetrySpace};
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_USER_MAPPED_FILE: return {Str::ErrorLocked, Str::FixLocked, Str::FixRestart};
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
        case ERROR_ELEVATION_REQUIRED:
            if (issue == Package) return {Str::ErrorReadPackage, Str::FixLocal, Str::FixPolicy};
            return {Str::ErrorAccess, Str::FixAdmin, Str::FixPolicy};
        case ERROR_FILENAME_EXCED_RANGE:
        case ERROR_INVALID_DRIVE: return {Str::ErrorLocation, Str::FixLocation, Str::FixSeparate};
        default: break;
    }
    switch (issue) {
        case Location: return {Str::ErrorLocation, Str::FixLocation, Str::FixSeparate};
        case Scope: return {Str::ErrorScope, Str::FixOriginal, Str::FixReinstall};
        case Maintenance: return {Str::ErrorMaintenance, Str::FixWait, Str::FixRestart};
        case Running: return {Str::ErrorRunning, Str::FixExit, Str::FixClient};
        case Locked: return {Str::ErrorLocked, Str::FixLocked, Str::FixRestart};
        case Write: return {Str::ErrorWrite, Str::FixWritable, Str::FixRestart};
        case Extract:
            if (detail.find(L"checksum") == detail.npos && detail.find(L"Checksum") == detail.npos &&
                !detail.starts_with(L"Extraction failed: Setup payload") && code != ERROR_CRC)
                return {Str::ErrorExtract, Str::FixWritable, Str::FixDownload};
            [[fallthrough]];
        case Package: return {Str::ErrorPackage, Str::FixDownload, Str::FixLocal};
        case Version:
            if (detail.starts_with(L"Invalid staged") || detail.starts_with(L"Staged "))
                return {Str::ErrorVersion, Str::FixQuarantine, Str::FixDownload};
            if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
                return {Str::ErrorMissing, Str::FixQuarantine, Str::FixReinstall};
            if (detail.starts_with(L"AppRuntime\\") || detail.starts_with(L"Existing application runtime")) {
                const auto keep = code == ERROR_INVALID_DATA ? Str::FixExtraFiles : Str::FixDamaged;
                return {Str::ErrorMismatch, keep, Str::FixNewFolder};
            }
            return {Str::ErrorVersion, Str::FixExit, Str::FixReinstall};
        case Replace: return {Str::ErrorReplace, Str::FixLocked, Str::FixSameFolder};
        default: return {Str::ErrorUnknown, Str::FixWritable, Str::FixRestart};
    }
}

}  // namespace

InstallGuidance DescribeInstallError(Lang lang, bool upgrade, int exit_code, InstallIssue issue,
                                      std::wstring_view diagnostic) {
    const DWORD code = SystemCode(diagnostic, issue);
    const auto advice = SelectAdvice(issue, code, diagnostic);
    InstallGuidance guide;
    guide.title = Text(lang, advice.title);
    guide.first = Text(lang, advice.first);
    guide.second = Text(lang, advice.second);
    guide.status = WithValue(lang, upgrade ? Str::ErrorUpgradeCode : Str::ErrorInstallCode, std::to_wstring(exit_code));
    if (code) guide.status += L" · " + WithValue(lang, Str::ErrorSystemCode, std::to_wstring(code));
    constexpr std::wstring_view prefix = L"AppRuntime\\";
    if (issue == InstallIssue::Version && diagnostic.starts_with(prefix)) {
        const auto end = diagnostic.find(L": error ");
        if (end != diagnostic.npos && end > prefix.size() && end < 1024 && diagnostic.find_first_of(L"\r\n") > end) {
            // Setup reports a path relative to the addressed runtime, omitting the digest folder.
            const auto relative = diagnostic.substr(prefix.size(), end - prefix.size());
            guide.file = WithValue(lang, Str::ErrorFile, L"AppRuntime\\…\\" + std::wstring(relative));
        }
    }
    return guide;
}

std::wstring InstallGuidance::Message(Lang lang, const std::wstring& log_path) const {
    std::wstring text = title + L"\n" + status;
    if (!file.empty()) text += L"\n" + file;
    text += L"\n\n1. " + first + L"\n2. " + second;
    if (!log_path.empty()) text += L"\n\n" + WithValue(lang, Str::ErrorLogPath, log_path);
    return text;
}

}  // namespace pulse::setup
