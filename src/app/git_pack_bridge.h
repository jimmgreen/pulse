#pragma once
#include "../common/git_pack_abi.h"
#include "git_status.h"

namespace pulse::app::git_bridge {

inline BOOL WINAPI AppendBytes(void* context, const char* data, DWORD length) noexcept {
    try {
        static_cast<std::string*>(context)->append(data, length);
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

// Shared with the standalone engine tests, which bind the entry point directly.
inline GitRunResult Invoke(git_pack::RunV1 run, const std::wstring& cwd, const std::wstring& args,
                           DWORD timeout_ms, bool merge_stderr) {
    GitRunResult result;
    if (!run || cwd.empty() || cwd.find(L'\0') != std::wstring::npos ||
        args.find(L'\0') != std::wstring::npos) return result;
    const git_pack::RequestV1 request{sizeof(git_pack::RequestV1), timeout_ms, merge_stderr ? TRUE : FALSE,
                                      cwd.c_str(), args.c_str(), AppendBytes, &result.out};
    git_pack::ReplyV1 reply{sizeof(git_pack::ReplyV1), FALSE, FALSE, 0};
    if (!run(&request, &reply) || reply.size != sizeof(reply)) return {};
    result.started = reply.started != FALSE;
    result.timed_out = reply.timed_out != FALSE;
    result.exit_code = reply.exit_code;
    return result;
}

} // namespace pulse::app::git_bridge
