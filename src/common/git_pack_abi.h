#pragma once
// The host and the optional Git pack use separate static CRTs. All buffers are
// borrowed for the duration of a single synchronous call. Output is binary:
// Git's -z records and blob contents can both contain embedded zero bytes.
#include <windows.h>

namespace pulse::git_pack {

inline constexpr char kEntryPoint[] = "PulseGitRunV1";
using WriteBytes = BOOL (WINAPI*)(void* context, const char* data, DWORD length) noexcept;

struct RequestV1 {
    DWORD size;
    DWORD timeout_ms;
    BOOL merge_stderr;
    const wchar_t* cwd;
    const wchar_t* arguments;
    WriteBytes write;
    void* context;
};

struct ReplyV1 {
    DWORD size;
    BOOL started;
    BOOL timed_out;
    DWORD exit_code;
};

// FALSE means the ABI call itself failed. Git failures (including a missing
// git.exe or a timeout) are represented in ReplyV1, not by retrying a command.
using RunV1 = BOOL (WINAPI*)(const RequestV1* request, ReplyV1* reply) noexcept;

} // namespace pulse::git_pack
