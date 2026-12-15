#pragma once

// Private, version-coupled ABI between the Pulse executable and Pulse.Git.dll.
// The caller owns all text/color buffers until the call returns. No STL types,
// CRT allocations or C++ exceptions cross the boundary.
#include <windows.h>
#include <d2d1.h>

namespace pulse::git_pack {

inline constexpr char kUiEntryPoint[] = "PulseGitGetUiV1";

enum class UiAction : DWORD {
    Changed, Reveal, Terms, Sync, Pull, Push, Fetch, SwitchBranch, CheckoutRemote,
    CreateBranch, MergeBranch, StashApply, StashDrop, OpenHistory
};

// Notifications are synchronous on the creating UI thread. Copy borrowed text
// before posting work. value is the stash decision for SwitchBranch or the new
// plain-language setting for Terms. Reveal carries a full path in arg1.
using UiNotify = void (WINAPI*)(void* context, UiAction action, const wchar_t* root,
                                const wchar_t* arg1, const wchar_t* arg2, int value) noexcept;

struct UiShowV1 {
    DWORD size;
    HWND owner;
    const wchar_t* root;
    const wchar_t* focus;
    POINT anchor;
    D2D1_COLOR_F accent;
    DWORD language;
    int tab;
    BOOL dark;
    BOOL plain;
    BOOL above;
    int font_percent;
    int text_mode;
    DWORD token_count;
    const bool* light_set;
    const bool* dark_set;
    const D2D1_COLOR_F* light_colors;
    const D2D1_COLOR_F* dark_colors;
};

// Hold the verified file lease and module reference from create through destroy.
// All calls are UI-thread-only. Before removing the pack, check busy on every
// session, then destroy all sessions outside callbacks. hide is NOT a release.
struct UiV1 {
    DWORD size;
    void* (WINAPI* create)(UiNotify notify, void* context) noexcept;
    void (WINAPI* destroy)(void* session) noexcept;
    BOOL (WINAPI* show)(void* session, const UiShowV1* request) noexcept;
    BOOL (WINAPI* branches)(void* session, const UiShowV1* request) noexcept;
    void (WINAPI* refresh)(void* session, const wchar_t* root) noexcept;
    void (WINAPI* hide)(void* session) noexcept;
    BOOL (WINAPI* busy)(void* session) noexcept;
};
using GetUiV1 = const UiV1* (WINAPI*)() noexcept;

} // namespace pulse::git_pack

#ifdef PULSE_GIT_PACK_UI
extern "C" IMAGE_DOS_HEADER __ImageBase;
namespace pulse::git_pack {
inline HINSTANCE UiInstance() noexcept { return reinterpret_cast<HINSTANCE>(&__ImageBase); }

// Nested modal message loops must not let the host unload our window procedures
// while any of them is still executing.
inline thread_local unsigned dispatch_depth = 0;
struct UiDispatch {
    UiDispatch() noexcept { ++dispatch_depth; }
    ~UiDispatch() { --dispatch_depth; }
};
} // namespace pulse::git_pack
#endif
