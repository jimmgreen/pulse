#include "../common/git_pack_abi.h"

#if defined(PULSE_GIT_RUNNER_TEST_ONLY) || defined(PULSE_GIT_PACK_UI)
#include "../app/git_pack_bridge.h"
#endif

#include <algorithm>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::git_pack {
namespace {

std::wstring Variable(const wchar_t* name) {
    const DWORD capacity = GetEnvironmentVariableW(name, nullptr, 0);
    if (!capacity) return {};
    std::wstring value(capacity, L'\0');
    const DWORD length = GetEnvironmentVariableW(name, value.data(), capacity);
    if (!length || length >= capacity) return {};
    value.resize(length);
    return value;
}

std::wstring Candidate(std::wstring_view dir, const wchar_t* suffix) {
    // Only explicitly configured, drive-absolute directories. In particular,
    // empty PATH entries, "." and drive-relative paths must not resolve a
    // git.exe beside whichever file the user happens to be browsing.
    if (dir.size() < 3 || dir[1] != L':' || (dir[2] != L'\\' && dir[2] != L'/') ||
        !((dir[0] >= L'A' && dir[0] <= L'Z') || (dir[0] >= L'a' && dir[0] <= L'z'))) return {};
    std::wstring path(dir);
    if (path.back() != L'\\' && path.back() != L'/') path.push_back(L'\\');
    path += suffix;
    const auto attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return path;
}

std::wstring FindGitExe() {
    const auto path = Variable(L"PATH");
    std::wstring_view rest(path);
    while (!rest.empty()) {
        const auto separator = rest.find(L';');
        auto dir = rest.substr(0, separator);
        if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"')
            dir = dir.substr(1, dir.size() - 2);
        if (auto exe = Candidate(dir, L"git.exe"); !exe.empty()) return exe;
        if (separator == std::wstring_view::npos) break;
        rest.remove_prefix(separator + 1);
    }
    for (auto name : {L"ProgramFiles", L"ProgramW6432", L"ProgramFiles(x86)"}) {
        if (auto exe = Candidate(Variable(name), L"Git\\cmd\\git.exe"); !exe.empty()) return exe;
    }
    return Candidate(Variable(L"LOCALAPPDATA"), L"Programs\\Git\\cmd\\git.exe");
}

std::vector<wchar_t> GitEnvironment() {
    std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> env(GetEnvironmentStringsW(),
                                                                    FreeEnvironmentStringsW);
    if (!env) return {};
    std::vector<wchar_t> block;
    constexpr std::wstring_view prompt = L"GIT_TERMINAL_PROMPT=";
    for (const wchar_t* p = env.get(); *p;) {
        const size_t n = std::wcslen(p) + 1;
        if (_wcsnicmp(p, prompt.data(), prompt.size()) != 0) block.insert(block.end(), p, p + n);
        p += n;
    }
    block.insert(block.end(), prompt.begin(), prompt.end());
    block.push_back(L'0');
    block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

void Run(const RequestV1& request, ReplyV1& reply) {
    const auto exe = FindGitExe();
    if (exe.empty()) return;
    std::wstring command = L"\"" + exe + L"\" " + request.arguments;
    auto env = GitEnvironment();
    if (env.empty()) return;

    // Do not pass unrelated inheritable handles from Pulse or concurrent
    // workers into git. Finish all potentially throwing allocations first.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) return;
    std::vector<unsigned char> storage(size);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE read_end = nullptr, write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &sa, 0)) return;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, OPEN_EXISTING, 0, nullptr);
    PROCESS_INFORMATION pi{};
    if (nul != INVALID_HANDLE_VALUE && SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0) &&
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size)) {
        HANDLE handles[] = {write_end, nul};
        if (UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      handles, sizeof(handles), nullptr, nullptr)) {
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = nul;
            si.StartupInfo.hStdOutput = write_end;
            si.StartupInfo.hStdError = request.merge_stderr ? write_end : nul;
            reply.started = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                                            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                                            env.data(), request.cwd, &si.StartupInfo, &pi);
        }
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    CloseHandle(write_end);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!reply.started) {
        CloseHandle(read_end);
        return;
    }
    CloseHandle(pi.hThread);

    const ULONGLONG start = GetTickCount64();
    bool output_ok = true;
    char buffer[16384];
    auto drain = [&] {
        // A noisy helper must yield to the process-exit and timeout checks.
        DWORD avail = 0;
        for (unsigned reads = 0; reads < 16 &&
             PeekNamedPipe(read_end, nullptr, 0, nullptr, &avail, nullptr) && avail; ++reads) {
            DWORD got = 0;
            if (!ReadFile(read_end, buffer, (std::min)(avail, static_cast<DWORD>(sizeof(buffer))), &got, nullptr) || !got)
                return;
            if (output_ok && !request.write(request.context, buffer, got)) output_ok = false;
        }
    };
    for (;;) {
        drain();
        // Helpers may outlive git. Drain what's left, not until EOF.
        const DWORD wait = WaitForSingleObject(pi.hProcess, 15);
        if (wait == WAIT_OBJECT_0) {
            drain();
            break;
        }
        if (wait == WAIT_FAILED || GetTickCount64() - start > request.timeout_ms) {
            TerminateProcess(pi.hProcess, 1);
            reply.timed_out = TRUE;
            break;
        }
    }
    if (!GetExitCodeProcess(pi.hProcess, &reply.exit_code)) reply.exit_code = ERROR_GEN_FAILURE;
    if (!output_ok) reply.exit_code = ERROR_WRITE_FAULT;
    CloseHandle(pi.hProcess);
    CloseHandle(read_end);
}

} // namespace

#if defined(_M_IX86) && !defined(PULSE_GIT_RUNNER_TEST_ONLY)
#pragma comment(linker, "/EXPORT:PulseGitRunV1=_PulseGitRunV1@8")
#endif

extern "C"
#ifndef PULSE_GIT_RUNNER_TEST_ONLY
__declspec(dllexport)
#endif
BOOL WINAPI PulseGitRunV1(const RequestV1* request, ReplyV1* reply) noexcept {
    if (!request || request->size != sizeof(RequestV1) || !reply || reply->size != sizeof(ReplyV1) ||
        !request->cwd || !*request->cwd || !request->arguments || !request->write) return FALSE;
    *reply = {sizeof(ReplyV1), FALSE, FALSE, 0};
    try {
        Run(*request, *reply);
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

} // namespace pulse::git_pack

#if defined(PULSE_GIT_RUNNER_TEST_ONLY) || defined(PULSE_GIT_PACK_UI)
// The DLL's own engines and standalone tests use this local entry point.
// The host does not link this source and must use the verified loader.
namespace pulse::app {
GitRunResult RunGit(const std::wstring& cwd, const std::wstring& args, DWORD timeout_ms, bool merge_stderr) {
    return git_bridge::Invoke(git_pack::PulseGitRunV1, cwd, args, timeout_ms, merge_stderr);
}
} // namespace pulse::app
#endif
