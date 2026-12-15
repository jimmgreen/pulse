#pragma once

#include <windows.h>

namespace pulse::git_pack {

// Borrowed views, valid only during their callbacks. Never exchange an STL
// container or a pointer that has to be freed by the other static CRT.
struct StatusHeaderV1 {
    DWORD size;
    const wchar_t* branch;
    const wchar_t* head;
    const wchar_t* upstream;
    int ahead, behind, changed;
    SIZE_T files, directories;
};

struct StatusRequestV1 {
    DWORD size;
    const wchar_t* root;
    DWORD timeout_ms;
    void* context;
    BOOL (WINAPI* header)(void*, const StatusHeaderV1*) noexcept;
    // count == 0 denotes a file; a directory always contains at least one change.
    BOOL (WINAPI* entry)(void*, const wchar_t* path, BYTE mark, int count, BOOL untracked) noexcept;
};

struct RootRequestV1 {
    DWORD size;
    const wchar_t* directory;
    void* context;
    BOOL (WINAPI* found)(void*, const wchar_t* root) noexcept;
};

inline constexpr char kReadStatusEntry[] = "PulseGitReadStatusV1";
inline constexpr char kFindRootEntry[] = "PulseGitFindRootV1";
using ReadStatusV1 = BOOL (WINAPI*)(const StatusRequestV1*) noexcept;
using FindRootV1 = BOOL (WINAPI*)(const RootRequestV1*) noexcept;

} // namespace pulse::git_pack
