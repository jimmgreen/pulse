#pragma once
#include <windows.h>
#include <shellapi.h>
#include <string>
#include <string_view>
#include <cwctype>

namespace pulse::ops {
struct ShellCommandParts { std::wstring executable, arguments; };
bool SplitShellCommand(std::wstring_view command, ShellCommandParts& parts);
struct ShellCommandResult {
    DWORD error = ERROR_SUCCESS;
    DWORD create_error = ERROR_SUCCESS;
    bool elevation_requested = false;
};
struct ShellCommandApi {
    decltype(&CreateProcessW) create_process = ::CreateProcessW;
    decltype(&ShellExecuteExW) shell_execute = ::ShellExecuteExW;
};
ShellCommandResult LaunchShellCommand(const std::wstring& command, const std::wstring& directory,
    HWND owner, const ShellCommandApi& api = {});
// Legacy Shell New wizard (.lnk), or a Command-only ShellNew registry entry.
DWORD LaunchShellNew(const std::wstring& directory, const std::wstring& stem,
    const std::wstring& extension, const std::wstring& command, const ShellCommandApi& api = {});
struct ShellItemResult {
    DWORD error = ERROR_SUCCESS;
    DWORD process_id = 0; // zero is valid for a delegated/packaged activation
    DWORD mask = 0;
};
// Lower-case extension of the last path element ("" when there is none).
inline std::wstring LowerFileExtension(std::wstring_view file) {
    const size_t dot = file.find_last_of(L'.');
    if (dot == std::wstring_view::npos || file.find_first_of(L"\\/:", dot) != std::wstring_view::npos) return {};
    std::wstring extension(file.substr(dot));
    for (auto& c : extension) c = static_cast<wchar_t>(towlower(c));
    return extension;
}
// .exe / .com: the default action is always CreateProcess, so the shell's
// context-menu lookup for the default verb (SEE_MASK_INVOKEIDLIST) is skipped.
inline bool IsDirectExecutable(std::wstring_view file) {
    const auto extension = LowerFileExtension(file);
    return extension == L".exe" || extension == L".com";
}
// Programs and shortcuts that start something themselves: double-clicked, they
// get their own open lane so they never wait behind a document handoff.
inline bool IsProgramFile(std::wstring_view file) {
    const auto extension = LowerFileExtension(file);
    for (const wchar_t* program : {L".exe", L".com", L".lnk", L".appref-ms", L".bat", L".cmd", L".msc", L".pif", L".scr"})
        if (extension == program) return true;
    return false;
}
// Empty verb means the registered default action, not a hard-coded "open".
// The caller owns COM initialization; handoff completes on its worker thread.
ShellItemResult LaunchShellItem(const std::wstring& file, const std::wstring& verb,
    const std::wstring& arguments, const std::wstring& directory, HWND owner,
    const ShellCommandApi& api = {});
struct TerminalLaunchResult {
    DWORD error = ERROR_SUCCESS;
    DWORD open_error = ERROR_SUCCESS;
    bool elevation_requested = false;
};
// CRT-compatible, always-quoted single argument; doubles backslashes before
// embedded/closing quotes. Does not interpret shell or template metacharacters.
std::wstring QuoteWindowsArgument(std::wstring_view value);
std::wstring TerminalCommandLine(const std::wstring& directory);
TerminalLaunchResult LaunchTerminal(const std::wstring& executable, const std::wstring& arguments,
    const std::wstring& directory, HWND owner, const ShellCommandApi& api = {});
// "Open in terminal": Windows Terminal with `wt_arguments`, or - when wt.exe is
// not installed (Windows 10, removed) - PowerShell 7, Windows PowerShell, then
// cmd, each started in `directory`. `launched` receives the program tried last.
TerminalLaunchResult LaunchTerminalOrShell(const std::wstring& wt_arguments, const std::wstring& directory,
    HWND owner, const ShellCommandApi& api = {}, std::wstring* launched = nullptr);
}
