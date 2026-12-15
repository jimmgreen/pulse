#include "../shell_bridge/direct_reveal_hook.h"
#include "../shell_bridge/explorer_process_route.h"
#include <detours.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {
bool Gate() noexcept { return true; }
auto native_a = &CreateProcessA;
auto native_w = &CreateProcessW;
unsigned missed = 0;
// A miss must never open Explorer on the developer's desktop.
BOOL WINAPI BaselineA(LPCSTR a, LPSTR c, LPSECURITY_ATTRIBUTES p, LPSECURITY_ATTRIBUTES t,
    BOOL i, DWORD f, LPVOID e, LPCSTR d, LPSTARTUPINFOA s, LPPROCESS_INFORMATION out) {
    if ((!a && c && !_strnicmp(c, "explorer.exe ", 13)) ||
        (a && !_stricmp(strrchr(a, '\\') ? strrchr(a, '\\') + 1 : a, "explorer.exe"))) { ++missed; SetLastError(ERROR_CANCELLED); return FALSE; }
    return native_a(a, c, p, t, i, f, e, d, s, out);
}
BOOL WINAPI BaselineW(LPCWSTR a, LPWSTR c, LPSECURITY_ATTRIBUTES p, LPSECURITY_ATTRIBUTES t,
    BOOL i, DWORD f, LPVOID e, LPCWSTR d, LPSTARTUPINFOW s, LPPROCESS_INFORMATION out) {
    if (a && _wcsicmp(wcsrchr(a, L'\\') ? wcsrchr(a, L'\\') + 1 : a, L"explorer.exe") == 0) { ++missed; SetLastError(ERROR_CANCELLED); return FALSE; }
    return native_w(a, c, p, t, i, f, e, d, s, out);
}
bool ChildOK(BOOL started, PROCESS_INFORMATION& pi) {
    if (!started) return false;
    DWORD code = 1;
    bool ok = WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code) && code == 0;
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess); return ok;
}
}
int wmain(int argc, wchar_t** argv) {
    using namespace pulse::shell_bridge;
    if (argc == 4 && wcscmp(argv[1], L"--browse-v1") == 0) {
        wchar_t expected[32768]{};
        return GetEnvironmentVariableW(L"PULSE_TEST_REVEAL_PATH", expected, ARRAYSIZE(expected)) &&
            wcscmp(argv[2], L"select") == 0 && wcscmp(argv[3], expected) == 0 &&
            GetFileAttributesW(expected) != INVALID_FILE_ATTRIBUTES ? 0 : 1;
    }
    if (argc != 3 || !SetEnvironmentVariableW(L"PULSE_TEST_REVEAL_PATH", argv[2])) return 2;
    if (DetourTransactionBegin() || DetourUpdateThread(GetCurrentThread()) ||
        DetourAttach(reinterpret_cast<PVOID*>(&native_a), reinterpret_cast<PVOID>(&BaselineA)) ||
        DetourAttach(reinterpret_cast<PVOID*>(&native_w), reinterpret_cast<PVOID>(&BaselineW)) ||
        DetourTransactionCommit()) return 3;
    if (runtime::InstallDirectRevealHook(GetModuleHandleW(nullptr), Gate, nullptr) ||
        explorer_process::ConfigureForTest(argv[1], Gate)) return 4;
    std::wstring command = L"explorer.exe /select,\"" + std::wstring(argv[2]) + L"\"";
    const auto bytes = WideCharToMultiByte(CP_ACP, 0, command.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!bytes) return 5;
    std::vector<char> ansi(bytes);
    if (!WideCharToMultiByte(CP_ACP, 0, command.c_str(), -1, ansi.data(), bytes, nullptr, nullptr)) return 5;
    auto w = reinterpret_cast<decltype(&CreateProcessW)>(GetProcAddress(GetModuleHandleW(L"kernel32"), "CreateProcessW"));
    auto a = reinterpret_cast<decltype(&CreateProcessA)>(GetProcAddress(GetModuleHandleW(L"kernel32"), "CreateProcessA"));
    wchar_t win_w[MAX_PATH]{}; char win_a[MAX_PATH]{};
    if (!GetWindowsDirectoryW(win_w, MAX_PATH) || !GetWindowsDirectoryA(win_a, MAX_PATH)) return 6;
    const auto exe_w = std::wstring(win_w) + L"\\explorer.exe";
    const auto exe_a = std::string(win_a) + "\\explorer.exe";
    PROCESS_INFORMATION pi{}; STARTUPINFOW sw{sizeof(sw)}; STARTUPINFOA sa{sizeof(sa)};
    bool wide = ChildOK(w(exe_w.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &sw, &pi), pi);
    bool narrow = ChildOK(a(exe_a.c_str(), ansi.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &sa, &pi), pi);
    bool bare = ChildOK(a(nullptr, ansi.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &sa, &pi), pi);
    auto shadow_dir = std::filesystem::path(argv[2]).parent_path() /
        (L"identity-" + std::to_wstring(GetCurrentProcessId()));
    if (!std::filesystem::create_directory(shadow_dir) ||
        !std::filesystem::create_directory(shadow_dir / L"explorer.exe")) return 7;
    const auto saved_dir = std::filesystem::current_path();
    std::filesystem::current_path(shadow_dir);
    const auto shadow_before = missed;
    bool shadow = !a(nullptr, ansi.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &sa, &pi) &&
        GetLastError() == ERROR_CANCELLED && missed == shadow_before + 1;
    std::filesystem::current_path(saved_dir);
    const auto before = missed;
    bool bypass = !a(exe_a.c_str(), ansi.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, nullptr, &sa, &pi) &&
        GetLastError() == ERROR_CANCELLED && missed == before + 1;
    std::printf("W_select=%d A_select=%d bare_select=%d shadow_native=%d unsupported_native=%d ACP=%u\n", wide, narrow, bare, shadow, bypass, GetACP());
    return wide && narrow && bare && shadow && bypass ? 0 : 1;
}
