#include "setup_error.h"
#include "setup_common.h"

#include <cstdio>

namespace {
using namespace pulse::setup;
int failures = 0;
void Check(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    if (!ok) ++failures;
}
}

int main() {
    using namespace pulse::setup;
    using enum InstallIssue;
    const auto describe = [](InstallIssue issue, std::wstring_view detail, int exit = kExitPrepareFailed) {
        return DescribeInstallError(Lang::ZhHans, true, exit, issue, detail);
    };
    const auto missing = describe(Version, L"Existing application runtime failed verification: " + Win32Error(ERROR_FILE_NOT_FOUND));
    Check(missing.title == Text(Lang::ZhHans, Str::ErrorMissing) && missing.first == Text(Lang::ZhHans, Str::FixQuarantine) &&
        missing.second == Text(Lang::ZhHans, Str::FixReinstall) && missing.status.find(L"7") != std::wstring::npos &&
        missing.status.ends_with(L" 2"), "reported upgrade failure explains missing files and distinguishes setup 7 from Windows 2");
    const auto item = describe(Version, L"AppRuntime\\licenses\\Pulse\\LICENSE: error 23: CRC");
    Check(item.file.ends_with(L"AppRuntime\\…\\licenses\\Pulse\\LICENSE") && item.title == Text(Lang::ZhHans, Str::ErrorMismatch),
        "a failed repair identifies the affected file");
    Check(describe(Version, L"Invalid staged application runtime: error 2: missing").second == Text(Lang::ZhHans, Str::FixDownload),
        "bad staging is distinct from an incomplete installed runtime");
    Check(describe(Extract, L"Extraction failed: Cannot write D:\\v1.0.63\\test (2)\\file (112): full").title ==
        Text(Lang::ZhHans, Str::ErrorSpace), "payload disk full uses the last delimited code");
    Check(item.first == Text(Lang::ZhHans, Str::FixDamaged) && item.second == Text(Lang::ZhHans, Str::FixNewFolder),
        "mismatched content does not recommend retrying the unusable same directory");
    Check(describe(Package, L"Cannot open setup image (5): denied").title == Text(Lang::ZhHans, Str::ErrorReadPackage),
        "an unreadable download is not a write failure in the installation directory");
    Check(describe(Extract, L"Extraction failed: Checksum mismatch for pulse.exe").title == Text(Lang::ZhHans, Str::ErrorPackage),
        "corrupted download needs a fresh copy");
    Check(describe(Write, L"Cannot write data: error 5: denied").title == Text(Lang::ZhHans, Str::ErrorAccess),
        "write access has specific guidance");
    Check(describe(Locked, L"Installation file preflight failed (Win32 32).\nPID 112").status.ends_with(L" 32"),
        "lock owner PID does not override the Windows code");
    Check(describe(Replace, L"Cannot replace file: error 32: busy\nRollback pending: error 5", kExitFatalInstall).title ==
        Text(Lang::ZhHans, Str::ErrorRecovery), "pending recovery takes precedence over a lock");
    Check(describe(Explorer, L"Application files were installed, but Explorer bridge provisioning failed (Win32 5).", kExitFailed).title ==
        Text(Lang::ZhHans, Str::ErrorExplorer), "committed install is never reported as rolled back");
    Check(describe(Index, L"Index location migration failed: 112", kExitFailed).status.find(L"112") == std::wstring::npos,
        "process exit codes are not presented as Windows errors");
    Check(describe(Index, L"Cannot verify index service: error 5", kExitFatalInstall).title == Text(Lang::ZhHans, Str::ErrorIndex),
        "index service failure during commit is not described as an installation folder error");
    Check(describe(Extract, L"Extraction failed: Setup payload is corrupt (xz error 5).").status.find(L"5") == std::wstring::npos,
        "an xz decoder result is not a Windows access denial");
    for (auto lang : {Lang::ZhHans, Lang::ZhHant, Lang::En}) {
        bool ok = true;
        for (int i = 0; i <= static_cast<int>(Move); ++i) {
            const auto guide = DescribeInstallError(lang, false, kExitPrepareFailed, static_cast<InstallIssue>(i),
                                                    L"internal diagnostic " + std::wstring(8192, L'x'));
            const auto text = guide.Message(lang, L"D:\\setup.log");
            ok = ok && !guide.title.empty() && !guide.first.empty() && !guide.second.empty() &&
                text.find(L"internal diagnostic") == text.npos && text.find(L"%1") == text.npos &&
                text.find(Text(lang, Str::ErrorRolledBack)) == text.npos && text.ends_with(L"D:\\setup.log");
        }
        Check(ok, "all issue families have localized, bounded advice with a log path");
    }
    return failures ? 1 : 0;
}
