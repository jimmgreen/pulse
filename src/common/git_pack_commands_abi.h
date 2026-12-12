#pragma once
#include <windows.h>

namespace pulse::git_pack {
inline constexpr char kCommandEntryPoint[] = "PulseGitCommandV1";

enum class Command : DWORD {
    Status, Pull, Push, Sync, Fetch, SwitchBranch, CheckoutRemote, CreateBranch, MergeBranch,
    StashApply, StashDrop, FileSummary, QuickStage, QuickUnstage, QuickDiscard, QuickRestore
};

struct CommandRequestV1 {
    DWORD size;
    Command command;
    const wchar_t* root;
    const wchar_t* arg1;
    const wchar_t* arg2;
    BOOL flag;
    DWORD language;
};

struct CommandReplyV1 {
    DWORD size;
    BOOL ok, git_missing, conflicts, rejected, divergent;
    BOOL summary_valid, staged, unstaged, untracked, binary, has_head;
    int added, deleted, first_hunk_line;
    const wchar_t* message;
    const wchar_t* summary;
};

struct CommandSinkV1 {
    DWORD size;
    void* context;
    BOOL (WINAPI* reply)(void*, const CommandReplyV1*) noexcept;
    BOOL (WINAPI* diff)(void*, wchar_t, int, const wchar_t*) noexcept;
    BOOL (WINAPI* history)(void*, const wchar_t*, const wchar_t*, const wchar_t*, const wchar_t*) noexcept;
};
using InvokeCommandV1 = BOOL (WINAPI*)(const CommandRequestV1*, const CommandSinkV1*) noexcept;
enum class ConfirmKind : DWORD { Discard, Restore };
inline constexpr char kConfirmEntryPoint[] = "PulseGitConfirmV1";
struct ConfirmRequestV1 {
    DWORD size;
    ConfirmKind kind;
    HWND owner;
    float r, g, b, a;
    DWORD language;
    BOOL dark, plain, untracked;
    const wchar_t* relative;
    const wchar_t* revision;
};
using ConfirmV1 = BOOL (WINAPI*)(const ConfirmRequestV1*) noexcept;


} // namespace pulse::git_pack
