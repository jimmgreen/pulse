#include "../common/native_browse_launch.h"
#include "direct_reveal_hook.h"
#include "explorer_process_route.h"
#include "../common/browse_request.h"
#include "../common/explorer_launch_request.h"
#include "../common/direct_reveal_client.h"
#include <detours.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>
#include <string_view>
namespace pulse::shell_bridge::runtime {
namespace {
using Microsoft::WRL::ComPtr;

bool IsLocalDrivePath(std::wstring_view value) noexcept {
    return value.size() >= 3 &&
        ((value[0] >= L'A' && value[0] <= L'Z') || (value[0] >= L'a' && value[0] <= L'z')) &&
        value[1] == L':' && value[2] == L'\\' &&
        value.find(L'\0') == value.npos && value.find(L'\r') == value.npos && value.find(L'\n') == value.npos;
}

std::wstring_view TrimWhitespace(std::wstring_view text) noexcept {
    while (!text.empty() && (text.front() == L' ' || text.front() == L'\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == L' ' || text.back() == L'\t')) text.remove_suffix(1);
    return text;
}

bool StripMatchingQuotes(std::wstring_view& text) noexcept {
    if (text.size() >= 2 && text.front() == L'"' && text.back() == L'"') {
        text.remove_prefix(1);
        text.remove_suffix(1);
        return true;
    }
    return false;
}

bool EndsWithInsensitive(std::wstring_view text, std::wstring_view suffix) noexcept {
    return text.size() >= suffix.size() &&
        CompareStringOrdinal(text.data() + (text.size() - suffix.size()), static_cast<int>(suffix.size()),
            suffix.data(), static_cast<int>(suffix.size()), TRUE) == CSTR_EQUAL;
}

bool StartsWithInsensitive(std::wstring_view text, std::wstring_view prefix) noexcept {
    return text.size() >= prefix.size() &&
        CompareStringOrdinal(text.data(), static_cast<int>(prefix.size()),
            prefix.data(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

std::wstring SystemExplorerPath() {
    wchar_t windows[32768]{};
    const UINT length = GetWindowsDirectoryW(windows, 32768);
    if (!length || length >= 32768) return {};
    return std::wstring(windows, length) + L"\\explorer.exe";
}

bool HasNoAppPathOverride(const wchar_t* key_name) noexcept {
    for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        for (REGSAM view : {KEY_WOW64_32KEY, KEY_WOW64_64KEY}) {
            HKEY key = nullptr;
            const LSTATUS status = RegOpenKeyExW(root, key_name, 0, KEY_READ | view, &key);
            if (key) RegCloseKey(key);
            if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) return false;
        }
    }
    return true;
}

bool IsSystemExplorerFile(const wchar_t* file, const wchar_t* directory) noexcept {
    try {
        if (!file || !*file) return false;
        const auto executable = SystemExplorerPath();
        if (executable.empty()) return false;
        std::wstring_view raw = TrimWhitespace(file);
        StripMatchingQuotes(raw);
        if (raw.empty() || raw.find(L'"') != raw.npos) return false;
        std::wstring candidate(raw);
        const bool extensionless = _wcsicmp(candidate.c_str(), L"explorer") == 0;
        if (extensionless || _wcsicmp(candidate.c_str(), L"explorer.exe") == 0) {
            if (directory && *directory) return false;
            // ShellExecute additionally consults App Paths, unlike SearchPath.
            // Any override (including unreadable keys) keeps the call native.
            if (!HasNoAppPathOverride(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\explorer.exe"))
                return false;
            if (extensionless) {
                // Geek passes "explorer" and a separate directory. Resolve the
                // literal name and competing Shell extensions before assuming .exe.
                if (!HasNoAppPathOverride(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\explorer"))
                    return false;
                wchar_t cwd[MAX_PATH]{};
                const DWORD n = GetCurrentDirectoryW(ARRAYSIZE(cwd), cwd);
                if (!n || n >= ARRAYSIZE(cwd) || !IsLocalDrivePath(cwd)) return false;
                const wchar_t* dirs[] = {cwd, nullptr};
                wchar_t program[MAX_PATH] = L"explorer";
                if (!PathResolve(program, dirs, PRF_TRYPROGRAMEXTENSIONS) ||
                    _wcsicmp(program, executable.c_str()) != 0) return false;
            }
            wchar_t resolved[32768]{};
            const DWORD found = SearchPathW(nullptr, L"explorer.exe", nullptr, 32768, resolved, nullptr);
            return found && found < 32768 &&
                CompareStringOrdinal(resolved, -1, executable.c_str(), -1, TRUE) == CSTR_EQUAL;
        }
        return CompareStringOrdinal(candidate.c_str(), -1, executable.c_str(), -1, TRUE) == CSTR_EQUAL;
    } catch (...) {
        return false;
    }
}

bool ExpandEnvIfNeeded(std::wstring_view raw, std::wstring& expanded) {
    expanded.assign(raw);
    if (expanded.find(L'%') == std::wstring::npos) return true;
    wchar_t buffer[32768]{};
    const DWORD count = ExpandEnvironmentStringsW(expanded.c_str(), buffer, 32768);
    if (!count || count >= 32768) return false;
    expanded.assign(buffer, count - 1);
    return true;
}

bool NormalizeLocalPath(std::wstring& path) {
    for (auto& ch : path) if (ch == L'/') ch = L'\\';
    if (path.starts_with(L"\\\\?\\") && path.size() >= 7 && path[5] == L':') path.erase(0, 4);
    return IsLocalDrivePath(path);
}

bool ResolveExplorerParameters(const wchar_t* parameters, DirectShellAction& action, std::wstring& path, unsigned depth) noexcept;

// Offline-only .lnk inspection (never calls IShellLink::Resolve, so it never blocks
// on network shares, distributed link tracking, or shell search dialogs).
bool ResolveShortcutFile(const std::wstring& lnk_path, DirectShellAction& action, std::wstring& out_path, unsigned depth) noexcept {
    action = DirectShellAction::None;
    out_path.clear();
    if (depth > 1) return false;
    try {
        struct ComScope {
            bool active = false;
            ~ComScope() { if (active) CoUninitialize(); }
        } com_scope{};
        ComPtr<IShellLinkW> link;
        HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
        if (hr == CO_E_NOTINITIALIZED) {
            hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(hr)) {
                com_scope.active = true;
                hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
            }
        }
        if (FAILED(hr) || !link) return false;

        ComPtr<IPersistFile> persist;
        if (FAILED(link.As(&persist)) || !persist) return false;
        if (FAILED(persist->Load(lnk_path.c_str(), STGM_READ))) return false;
        persist.Reset();

        wchar_t args_buf[2048]{};
        if (FAILED(link->GetArguments(args_buf, ARRAYSIZE(args_buf)))) args_buf[0] = L'\0';
        const std::wstring_view args = TrimWhitespace(args_buf);

        std::wstring target;
        wchar_t target_buf[32768]{};
        if (link->GetPath(target_buf, ARRAYSIZE(target_buf), nullptr, SLGP_RAWPATH) == S_OK && target_buf[0]) {
            if (!ExpandEnvIfNeeded(target_buf, target)) return false;
        }
        if (target.empty()) {
            PIDLIST_ABSOLUTE pidl = nullptr;
            if (SUCCEEDED(link->GetIDList(&pidl)) && pidl) {
                std::wstring pidl_path(32768, L'\0');
                const BOOL ok = SHGetPathFromIDListEx(pidl, pidl_path.data(), static_cast<DWORD>(pidl_path.size()), GPFIDL_DEFAULT);
                CoTaskMemFree(pidl);
                if (ok) {
                    pidl_path.resize(wcslen(pidl_path.c_str()));
                    target = std::move(pidl_path);
                }
            }
        }
        if (!NormalizeLocalPath(target)) return false;

        if (!args.empty()) {
            // Only handle shortcuts explicitly targeting explorer.exe with folder/select arguments.
            const auto explorer = SystemExplorerPath();
            if (explorer.empty() || CompareStringOrdinal(target.c_str(), -1, explorer.c_str(), -1, TRUE) != CSTR_EQUAL)
                return false;
            const bool resolved = ResolveExplorerParameters(std::wstring(args).c_str(), action, out_path, depth + 1);
            if (!resolved) action = DirectShellAction::Unsupported;
            return resolved;
        }

        const DWORD attrs = GetFileAttributesW(target.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
        action = DirectShellAction::OpenFolder;
        out_path = std::move(target);
        return true;
    } catch (...) {
        action = DirectShellAction::None;
        out_path.clear();
        return false;
    }
}

bool ResolveLocalDirectoryOrShortcut(std::wstring candidate, DirectShellAction& action, std::wstring& out_path, unsigned depth) noexcept {
    action = DirectShellAction::None;
    out_path.clear();
    try {
        if (!NormalizeLocalPath(candidate)) return false;
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) return false;
        if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            action = DirectShellAction::OpenFolder;
            out_path = std::move(candidate);
            return true;
        }
        if (EndsWithInsensitive(candidate, L".lnk")) {
            return ResolveShortcutFile(candidate, action, out_path, depth);
        }
        return false;
    } catch (...) {
        action = DirectShellAction::None;
        out_path.clear();
        return false;
    }
}

bool ResolveExplorerParameters(const wchar_t* parameters, DirectShellAction& action, std::wstring& path, unsigned depth) noexcept {
    action = DirectShellAction::None;
    path.clear();
    try {
        if (!parameters) return false;
        browse::Request request;
        if (explorer_launch::ClassifyShellParameters(parameters, request) != browse::Match::Supported)
            return false;
        if (request.intent == browse::Intent::Reveal) {
            action = DirectShellAction::Reveal;
            path = std::move(request.path);
            return true;
        }
        return ResolveLocalDirectoryOrShortcut(std::move(request.path), action, path, depth);
    } catch (...) {
        action = DirectShellAction::None;
        path.clear();
        return false;
    }
}

bool AnsiToWide(const char* input, std::wstring& output) {
    output.clear();
    if (!input || !*input) return true;
    const int chars = MultiByteToWideChar(CP_ACP, 0, input, -1, nullptr, 0);
    if (chars <= 1) return false;
    output.resize(static_cast<size_t>(chars - 1));
    return MultiByteToWideChar(CP_ACP, 0, input, -1, output.data(), chars) == chars;
}

bool ShiftHeld() noexcept {
    return (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
}

constexpr ULONG kLegacyExecuteExIcon = 0x00000010; // Ignored by Windows Vista and later.
constexpr ULONG kProcessOpenMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
constexpr ULONG kDirectExecuteExMask =
    SEE_MASK_INVOKEIDLIST |
    kLegacyExecuteExIcon |
    SEE_MASK_NOCLOSEPROCESS |
    SEE_MASK_NOASYNC |
    SEE_MASK_DOENVSUBST |
    SEE_MASK_FLAG_NO_UI |
    SEE_MASK_UNICODE |
    SEE_MASK_NO_CONSOLE |
    SEE_MASK_ASYNCOK |
    SEE_MASK_NOQUERYCLASSSTORE |
    SEE_MASK_WAITFORINPUTIDLE |
    SEE_MASK_FLAG_LOG_USAGE |
    SEE_MASK_NOZONECHECKS;

bool SupportedExecuteExMask(ULONG mask) noexcept {
    // INVOKEIDLIST includes IDLIST. The high bit on its own is not a documented flag.
    return !(mask & ~kDirectExecuteExMask) &&
        (mask & SEE_MASK_INVOKEIDLIST) != (SEE_MASK_INVOKEIDLIST & ~SEE_MASK_IDLIST);
}

bool CanReuseFolderWindow(ULONG mask, INT show, LPCWSTR verb, LPCWSTR parameters) noexcept {
    return show == SW_SHOWNORMAL && (mask & kProcessOpenMask) == kProcessOpenMask &&
        (!verb || !*verb || !_wcsicmp(verb, L"open")) && (!parameters || !*parameters);
}

bool ExpandExecuteExPath(ULONG mask, LPCWSTR& value, std::wstring& expanded) {
    if (!(mask & SEE_MASK_DOENVSUBST) || !value || !wcschr(value, L'%')) return true;
    if (!ExpandEnvIfNeeded(value, expanded)) return false;
    value = expanded.c_str();
    return true;
}

struct ExecuteExTarget {
    LPCWSTR file = nullptr;
    LPCWSTR directory = nullptr;
    std::wstring file_storage, directory_storage;

    bool Read(const SHELLEXECUTEINFOW& info) {
        if (!SupportedExecuteExMask(info.fMask)) return false;
        directory = info.lpDirectory;
        if (!ExpandExecuteExPath(info.fMask, directory, directory_storage)) return false;
        const ULONG idlist = info.fMask & SEE_MASK_INVOKEIDLIST;
        if (idlist && info.lpIDList) {
            file_storage.resize(32768);
            if (!SHGetPathFromIDListEx(reinterpret_cast<PCIDLIST_ABSOLUTE>(info.lpIDList),
                    file_storage.data(), static_cast<DWORD>(file_storage.size()), GPFIDL_DEFAULT)) return false;
            file = file_storage.c_str();
            return true;
        }
        if (idlist == SEE_MASK_IDLIST) return false;
        file = info.lpFile;
        return ExpandExecuteExPath(info.fMask, file, file_storage);
    }
};

thread_local bool g_entering_direct_shell = false;
struct ReentrancyGuard {
    bool entered = false;
    ReentrancyGuard() noexcept {
        if (!g_entering_direct_shell) {
            g_entering_direct_shell = true;
            entered = true;
        }
    }
    ~ReentrancyGuard() {
        if (entered) g_entering_direct_shell = false;
    }
};

pulse::DirectRevealResult SendAction(DirectShellAction action, const std::wstring& path,
    DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    pulse::DirectRevealResult result = pulse::DirectRevealResult::Rejected;
    if (action == DirectShellAction::Reveal && reveal_sender) result = reveal_sender(path, 250);
    else if (action == DirectShellAction::OpenFolder && open_sender) result = open_sender(path, 250);
    // Preserve the classified delivery status for diagnostics. Every non-Accepted
    // result is eligible for one native fallback at the API boundary.
    return result == pulse::DirectRevealResult::NotHandled ? pulse::DirectRevealResult::Rejected : result;
}

decltype(&CreateProcessA) original_create_process_a = &CreateProcessA;
decltype(&CreateProcessW) original_create_process = &CreateProcessW;
decltype(&SHOpenFolderAndSelectItems) original = &SHOpenFolderAndSelectItems;
decltype(&ShellExecuteExW) original_execute_ex = &ShellExecuteExW;
decltype(&ShellExecuteW) original_execute = &ShellExecuteW;
decltype(&ShellExecuteExA) original_execute_ex_a = &ShellExecuteExA;
decltype(&ShellExecuteA) original_execute_a = &ShellExecuteA;
std::atomic<DirectRevealGate> enabled{nullptr};
std::atomic<DirectRevealObserver> observe{nullptr};
std::atomic<DirectRevealSender> send{&DefaultDirectRevealSend};
std::atomic<DirectRevealSender> open_send{&DefaultDirectOpenFolderSend};
std::atomic<bool> installed_flag{false};
void Observed(const char* entry, pulse::DirectRevealResult result) noexcept {
    if (auto callback = observe.load(std::memory_order_acquire)) callback(entry, static_cast<unsigned>(result));
}
std::mutex install_mutex;
bool ProcessRouteEnabled() noexcept {
    const auto gate = enabled.load(std::memory_order_acquire);
    return gate && gate();
}
BOOL WINAPI CreateExplorerProcess(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
    BOOL inherit, DWORD flags, LPVOID env, LPCWSTR cwd, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION pi) {
    const DWORD incoming = GetLastError();
    BOOL result = FALSE;
    if (!g_entering_direct_shell && explorer_process::TryRoute(original_create_process, app, cmd, pa, ta, inherit, flags,
            env, cwd, startup, pi, result)) return result;
    SetLastError(incoming);
    return explorer_process::FallbackCreateProcess(original_create_process, app, cmd, pa, ta, inherit, flags, env, cwd, startup, pi);
}

// A caller can supply the image as the first command token. Only use the Windows
// directory copy if none of the earlier CreateProcess search locations shadow it.
bool UnambiguousBareExplorer(std::wstring_view command, std::wstring& image) {
    const auto end = command.find_first_of(L" \t");
    auto token = command.substr(0, end);
    StripMatchingQuotes(token);
    if (CompareStringOrdinal(token.data(), static_cast<int>(token.size()), L"explorer.exe", -1, TRUE) != CSTR_EQUAL)
        return false;
    image = SystemExplorerPath();
    if (image.empty() || GetFileAttributesW(image.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    wchar_t buffer[32768];
    const auto clear = [&](std::wstring directory) {
        if (directory.empty()) return false;
        if (directory.back() != L'\\') directory += L'\\';
        directory += L"explorer.exe";
        if (!_wcsicmp(directory.c_str(), image.c_str())) return true;
        if (GetFileAttributesW(directory.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
        const DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    };
    auto n = GetModuleFileNameW(nullptr, buffer, ARRAYSIZE(buffer));
    if (!n || n >= ARRAYSIZE(buffer)) return false;
    const auto slash = std::wstring_view(buffer, n).rfind(L'\\');
    if (slash == std::wstring_view::npos || !clear(std::wstring(buffer, slash))) return false;
    n = GetCurrentDirectoryW(ARRAYSIZE(buffer), buffer);
    if (!n || n >= ARRAYSIZE(buffer) || !clear(buffer)) return false;
    n = GetSystemDirectoryW(buffer, ARRAYSIZE(buffer));
    return n && n < ARRAYSIZE(buffer) && clear(buffer) &&
        clear(image.substr(0, image.rfind(L'\\')) + L"\\System");
}

bool HasAnsiSelectOperand(const char* command) noexcept {
    for (; command && *command; ++command) {
        if (*command == '/' && !_strnicmp(command, "/select,", 8)) return true;
    }
    return false;
}

BOOL WINAPI CreateExplorerProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa, LPSECURITY_ATTRIBUTES ta,
    BOOL inherit, DWORD flags, LPVOID env, LPCSTR cwd, LPSTARTUPINFOA startup, LPPROCESS_INFORMATION pi) {
    const DWORD incoming = GetLastError();
    // A and W have different startup string contracts. Leave nonstandard
    // desktops, titles, reserved data and extended startup structures native.
    if (!g_entering_direct_shell && ProcessRouteEnabled() && startup && startup->cb == sizeof(*startup) &&
        !startup->lpReserved && !startup->lpDesktop && !startup->lpTitle && cmd &&
        !(flags & ~(CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT)) &&
        HasAnsiSelectOperand(cmd)) {
        try {
            std::wstring image, command, directory;
            const auto convert = [](LPCSTR source, std::wstring& out) {
                if (!source) return true;
                const int len = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, source, -1, nullptr, 0);
                if (!len) return false;
                out.resize(len);
                if (!MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, source, -1, out.data(), len)) return false;
                out.pop_back();
                return true;
            };
            if (convert(app, image) && convert(cmd, command) && convert(cwd, directory)) {
                if (!app && !UnambiguousBareExplorer(command, image)) image.clear();
                STARTUPINFOW wide{};
                static_assert(sizeof(wide) == sizeof(*startup));
                std::memcpy(&wide, startup, sizeof(wide)); // All three string pointers are null.
                BOOL result = FALSE;
                SetLastError(incoming);
                if (explorer_process::TryRoute(original_create_process, image.empty() ? nullptr : image.c_str(),
                    command.data(), pa, ta, inherit, flags, env, cwd ? directory.c_str() : nullptr,
                    &wide, pi, result)) return result;
            }
        } catch (...) { /* Preserve the original ANSI call on allocation failure. */ }
    }
    ReentrancyGuard guard;
    SetLastError(incoming);
    return original_create_process_a(app, cmd, pa, ta, inherit, flags, env, cwd, startup, pi);
}

HRESULT WINAPI Reveal(PCIDLIST_ABSOLUTE folder, UINT count, PCUITEMID_CHILD_ARRAY children, DWORD flags) {
    const auto gate = enabled.load(std::memory_order_acquire);
    if (!g_entering_direct_shell && gate && gate()) {
        const auto result = DispatchDirectRevealPidl(folder, count, children, flags, send.load(std::memory_order_acquire));
        Observed("SHOpenFolderAndSelectItems", result);
        if (!pulse::ShouldUseNativeBrowse(result)) return CompleteDirectReveal(result);
    }
    return FallbackDirectRevealPidl(original, folder, count, children, flags);
}
BOOL WINAPI ExecuteEx(SHELLEXECUTEINFOW* info) {
    auto result = pulse::DirectRevealResult::NotHandled;
    const auto gate = enabled.load(std::memory_order_acquire);
    if (!g_entering_direct_shell && gate && gate()) {
        result = DispatchDirectShellExecuteExW(info, send.load(std::memory_order_acquire), open_send.load(std::memory_order_acquire));
        Observed("ShellExecuteExW", result);
        if (!pulse::ShouldUseNativeBrowse(result)) {
            return CompleteDirectShellExecuteEx(info, result);
        }
    }
    ReentrancyGuard guard;
    return FallbackShellExecuteExW(result, original_execute_ex, info);
}
HINSTANCE WINAPI Execute(HWND window, LPCWSTR verb, LPCWSTR file, LPCWSTR parameters, LPCWSTR directory, INT show) {
    auto result = pulse::DirectRevealResult::NotHandled;
    const auto gate = enabled.load(std::memory_order_acquire);
    if (!g_entering_direct_shell && gate && gate()) {
        result = DispatchDirectShellExecuteW(verb, file, parameters, directory, show,
            send.load(std::memory_order_acquire), open_send.load(std::memory_order_acquire));
        Observed("ShellExecuteW", result);
        if (!pulse::ShouldUseNativeBrowse(result)) {
            return CompleteDirectShellExecute(result);
        }
    }
    ReentrancyGuard guard;
    return FallbackShellExecuteW(result, original_execute, window, verb, file, parameters, directory, show);
}
BOOL WINAPI ExecuteExA(SHELLEXECUTEINFOA* info) {
    auto result = pulse::DirectRevealResult::NotHandled;
    const auto gate = enabled.load(std::memory_order_acquire);
    if (!g_entering_direct_shell && gate && gate()) {
        result = DispatchDirectShellExecuteExA(info, send.load(std::memory_order_acquire), open_send.load(std::memory_order_acquire));
        Observed("ShellExecuteExA", result);
        if (!pulse::ShouldUseNativeBrowse(result)) {
            return CompleteDirectShellExecuteEx(info, result);
        }
    }
    ReentrancyGuard guard;
    return FallbackShellExecuteExA(result, original_execute_ex_a, info);
}
HINSTANCE WINAPI ExecuteA(HWND window, LPCSTR verb, LPCSTR file, LPCSTR parameters, LPCSTR directory, INT show) {
    auto result = pulse::DirectRevealResult::NotHandled;
    const auto gate = enabled.load(std::memory_order_acquire);
    if (!g_entering_direct_shell && gate && gate()) {
        result = DispatchDirectShellExecuteA(verb, file, parameters, directory, show,
            send.load(std::memory_order_acquire), open_send.load(std::memory_order_acquire));
        Observed("ShellExecuteA", result);
        if (!pulse::ShouldUseNativeBrowse(result)) {
            return CompleteDirectShellExecute(result);
        }
    }
    ReentrancyGuard guard;
    return FallbackShellExecuteA(result, original_execute_a, window, verb, file, parameters, directory, show);
}

struct Threads {
    std::vector<HANDLE> values;
    ~Threads() { for (HANDLE value : values) CloseHandle(value); }
};
}

bool DirectRevealPath(PCIDLIST_ABSOLUTE folder, UINT count, PCUITEMID_CHILD_ARRAY children,
    DWORD flags, std::wstring& path) noexcept {
    path.clear();
    if (!folder || flags || count > 1 || (count && (!children || !children[0]))) return false;
    PIDLIST_ABSOLUTE combined = nullptr;
    PCIDLIST_ABSOLUTE target = folder;
    if (count) {
        const auto child = children[0];
        if (ILIsEmpty(child)) return false;
        if (ILFindLastID(child) == child) {
            combined = ILCombine(folder, child);
            if (!combined) return false;
            target = combined;
        } else {
            // Some callers pass a desktop-relative PIDL in the child array.
            // Only an immediate child of this folder represents this request.
            const auto full = reinterpret_cast<PCIDLIST_ABSOLUTE>(child);
            if (!ILIsParent(folder, full, TRUE)) return false;
            target = full;
        }
    }
    try {
        std::wstring value(32768, L'\0');
        const BOOL ok = SHGetPathFromIDListEx(target, value.data(),
            static_cast<DWORD>(value.size()), GPFIDL_DEFAULT);
        CoTaskMemFree(combined); combined = nullptr;
        if (!ok) return false;
        value.resize(wcslen(value.c_str()));
        // Receiver supports local drive paths only. Network/virtual paths stay native.
        if (!IsLocalDrivePath(value)) return false;
        path = std::move(value); return true;
    } catch (...) { CoTaskMemFree(combined); return false; }
}

bool DirectExplorerSelection(const wchar_t* file, const wchar_t* parameters, std::wstring& path) noexcept {
    path.clear();
    if (!file || !parameters || !IsSystemExplorerFile(file, nullptr)) return false;
    DirectShellAction action = DirectShellAction::None;
    return ResolveExplorerParameters(parameters, action, path, 0) && action == DirectShellAction::Reveal;
}

bool ResolveDirectShellTarget(const wchar_t* verb, const wchar_t* file, const wchar_t* parameters,
    const wchar_t* directory, DirectShellAction& action, std::wstring& path) noexcept {
    action = DirectShellAction::None;
    path.clear();
    try {
        if (!file || !*file) return false;
        const bool empty_or_open = !verb || !*verb || _wcsicmp(verb, L"open") == 0;
        const bool explore = verb && _wcsicmp(verb, L"explore") == 0;
        if (!empty_or_open && !explore) return false;

        if (empty_or_open && parameters && *parameters && IsSystemExplorerFile(file, directory)) {
            const bool resolved = ResolveExplorerParameters(parameters, action, path, 0);
            if (!resolved) action = DirectShellAction::Unsupported;
            return resolved;
        }

        // Direct folder / folder-shortcut open requires no extra parameters.
        if (parameters && !TrimWhitespace(parameters).empty()) return false;

        std::wstring_view raw = TrimWhitespace(file);
        StripMatchingQuotes(raw);
        if (raw.empty() || raw.find(L'"') != raw.npos) return false;

        std::wstring candidate(raw);
        if (!IsLocalDrivePath(candidate) && !candidate.starts_with(L"\\\\?\\") && directory && *directory) {
            // Resolve bare relative filename (e.g. "MyFolder.lnk") against local lpDirectory.
            if (candidate.find_first_of(L":\\/") == std::wstring::npos && candidate != L"." && candidate != L"..") {
                std::wstring_view dir_view = TrimWhitespace(directory);
                StripMatchingQuotes(dir_view);
                std::wstring dir(dir_view);
                if (NormalizeLocalPath(dir)) {
                    if (!dir.empty() && dir.back() != L'\\') dir.push_back(L'\\');
                    candidate = dir + candidate;
                }
            }
        }
        return ResolveLocalDirectoryOrShortcut(std::move(candidate), action, path, 0);
    } catch (...) {
        action = DirectShellAction::None;
        path.clear();
        return false;
    }
}

bool ResolveDirectShellExecuteExTarget(const SHELLEXECUTEINFOW& info,
    DirectShellAction& action, std::wstring& path) noexcept {
    action = DirectShellAction::None;
    path.clear();
    try {
        if (info.cbSize != sizeof(info) || info.nShow == SW_HIDE) return false;
        ExecuteExTarget target;
        return target.Read(info) &&
            ResolveDirectShellTarget(info.lpVerb, target.file, info.lpParameters, target.directory, action, path);
    } catch (...) {
        action = DirectShellAction::None;
        path.clear();
        return false;
    }
}

bool ResolveDirectShellExecuteATarget(const char* verb, const char* file, const char* parameters,
    const char* directory, DirectShellAction& action, std::wstring& path) noexcept {
    action = DirectShellAction::None;
    path.clear();
    try {
        if (!file || !*file) return false;
        std::wstring wverb, wfile, wparams, wdir;
        if (!AnsiToWide(verb, wverb) || !AnsiToWide(file, wfile) ||
            !AnsiToWide(parameters, wparams) || !AnsiToWide(directory, wdir)) return false;
        return ResolveDirectShellTarget(
            verb ? wverb.c_str() : nullptr,
            wfile.c_str(),
            parameters ? wparams.c_str() : nullptr,
            directory ? wdir.c_str() : nullptr,
            action, path);
    } catch (...) {
        action = DirectShellAction::None;
        path.clear();
        return false;
    }
}

bool ResolveDirectShellExecuteExATarget(const SHELLEXECUTEINFOA& info,
    DirectShellAction& action, std::wstring& path) noexcept {
    action = DirectShellAction::None;
    path.clear();
    try {
        if (info.cbSize != sizeof(info) || info.nShow == SW_HIDE) return false;
        if (!SupportedExecuteExMask(info.fMask)) return false;
        std::wstring wverb, wfile, wparams, wdir;
        if (!AnsiToWide(info.lpVerb, wverb) || !AnsiToWide(info.lpFile, wfile) ||
            !AnsiToWide(info.lpParameters, wparams) || !AnsiToWide(info.lpDirectory, wdir)) return false;
        SHELLEXECUTEINFOW wide{};
        wide.cbSize = sizeof(wide);
        wide.fMask = info.fMask;
        wide.hwnd = info.hwnd;
        wide.lpVerb = info.lpVerb ? wverb.c_str() : nullptr;
        wide.lpFile = info.lpFile ? wfile.c_str() : nullptr;
        wide.lpParameters = info.lpParameters ? wparams.c_str() : nullptr;
        wide.lpDirectory = info.lpDirectory ? wdir.c_str() : nullptr;
        wide.nShow = info.nShow;
        wide.lpIDList = info.lpIDList;
        return ResolveDirectShellExecuteExTarget(wide, action, path);
    } catch (...) {
        action = DirectShellAction::None;
        path.clear();
        return false;
    }
}

namespace {
struct NativeShellError {
    DWORD value = GetLastError();
    ~NativeShellError() { SetLastError(value); }
};
bool NativeBrowseArguments(pulse::DirectRevealResult result, LPCWSTR verb, LPCWSTR file,
    LPCWSTR parameters, LPCWSTR directory, std::wstring& explorer, std::wstring& arguments, browse::Request& request) noexcept {
    if (result != pulse::DirectRevealResult::Rejected && result != pulse::DirectRevealResult::Indeterminate &&
        result != pulse::DirectRevealResult::Unsupported) return false;
    try {
        DirectShellAction action = DirectShellAction::None;
        std::wstring path;
        if (!ResolveDirectShellTarget(verb, file, parameters, directory, action, path) ||
            (action != DirectShellAction::OpenFolder && action != DirectShellAction::Reveal)) return false;
        explorer = SystemExplorerPath();
        if (explorer.empty()) return false;
        request = {action == DirectShellAction::Reveal ? browse::Intent::Reveal : browse::Intent::OpenFolder, path};
        arguments = (action == DirectShellAction::Reveal ? L"/select, " : L"") + explorer_launch::Quote(path);
        return true;
    } catch (...) { return false; }
}
bool WideToAnsiLossless(const std::wstring& wide, std::string& ansi) noexcept {
    try {
        const UINT page = GetACP();
        const DWORD flags = page == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS;
        BOOL replaced = FALSE;
        BOOL* used_default = page == CP_UTF8 ? nullptr : &replaced;
        const int bytes = WideCharToMultiByte(page, flags, wide.c_str(), -1, nullptr, 0, nullptr, used_default);
        if (bytes <= 0 || replaced) return false;
        ansi.resize(static_cast<size_t>(bytes));
        if (WideCharToMultiByte(page, flags, wide.c_str(), -1, ansi.data(), bytes, nullptr, used_default) != bytes || replaced) return false;
        std::wstring roundtrip;
        if (!AnsiToWide(ansi.c_str(), roundtrip) || roundtrip != wide) return false;
        ansi.resize(static_cast<size_t>(bytes - 1));
        return true;
    } catch (...) { return false; }
}
bool NativeBrowseArgumentsA(pulse::DirectRevealResult result, LPCSTR verb, LPCSTR file,
    LPCSTR parameters, LPCSTR directory, std::string& explorer, std::string& arguments, browse::Request& request) noexcept {
    try {
        std::wstring wverb, wfile, wparams, wdir, image, command;
        if (!AnsiToWide(verb, wverb) || !AnsiToWide(file, wfile) || !AnsiToWide(parameters, wparams) || !AnsiToWide(directory, wdir)) return false;
        return NativeBrowseArguments(result, verb ? wverb.c_str() : nullptr, file ? wfile.c_str() : nullptr,
            parameters ? wparams.c_str() : nullptr, directory ? wdir.c_str() : nullptr, image, command, request) &&
            WideToAnsiLossless(image, explorer) && WideToAnsiLossless(command, arguments);
    } catch (...) { return false; }
}
// Preserve the real directory association and hProcess. If no running Pulse
// accepted a normal open, its registered verb can still cold-start Pulse.
// Never resubmit an indeterminate request to that verb.
bool KeepDirectoryAssociation(pulse::DirectRevealResult result, ULONG mask,
                              LPCWSTR verb, LPCWSTR file, LPCWSTR parameters, INT show) noexcept {
    if (result != pulse::DirectRevealResult::Unsupported &&
        !(result == pulse::DirectRevealResult::Rejected && CanReuseFolderWindow(mask, show, verb, parameters))) return false;
    if (!(mask & SEE_MASK_NOCLOSEPROCESS) ||
        (mask & ~kProcessOpenMask) || (show != SW_SHOWNORMAL && show != SW_SHOWDEFAULT) ||
        (verb && *verb && _wcsicmp(verb,L"open") != 0) || (parameters && *parameters) ||
        !file || !IsLocalDrivePath(file)) return false;
    const wchar_t root[]{file[0],L':',L'\\',L'\0'};
    const UINT drive = GetDriveTypeW(root);
    if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK) return false;
    const DWORD attrs = GetFileAttributesW(file);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}
bool KeepDirectoryAssociationA(pulse::DirectRevealResult result, const SHELLEXECUTEINFOA& info) noexcept {
    if (!(info.fMask & SEE_MASK_NOCLOSEPROCESS) || (result != pulse::DirectRevealResult::Unsupported &&
        result != pulse::DirectRevealResult::Rejected)) return false;
    try {
        std::wstring verb,file,params;
        if (!AnsiToWide(info.lpVerb,verb) || !AnsiToWide(info.lpFile,file) || !AnsiToWide(info.lpParameters,params)) return false;
        return KeepDirectoryAssociation(result,info.fMask,verb.c_str(),file.c_str(),params.c_str(),info.nShow);
    } catch (...) { return false; }
}
bool NativeBrowseExArguments(pulse::DirectRevealResult result, const SHELLEXECUTEINFOW* info,
    std::wstring& explorer, std::wstring& arguments, browse::Request& request) noexcept {
    if (!info || info->cbSize != sizeof(*info)) return false;
    // Keep PIDL, class, site, and other target-specific inputs with the original call.
    if (info->fMask & SEE_MASK_IDLIST) return false;
    try {
        ExecuteExTarget target;
        return target.Read(*info) && NativeBrowseArguments(result, info->lpVerb, target.file,
            info->lpParameters, target.directory, explorer, arguments, request);
    } catch (...) { return false; }
}
bool NativeBrowseExArgumentsA(pulse::DirectRevealResult result, const SHELLEXECUTEINFOA* info,
    std::string& explorer, std::string& arguments, browse::Request& request) noexcept {
    if (!info || info->cbSize != sizeof(*info)) return false;
    try {
        std::wstring verb, file, parameters, directory, image, command;
        if (!AnsiToWide(info->lpVerb, verb) || !AnsiToWide(info->lpFile, file) ||
            !AnsiToWide(info->lpParameters, parameters) || !AnsiToWide(info->lpDirectory, directory)) return false;
        SHELLEXECUTEINFOW wide{};
        wide.cbSize = sizeof(wide); wide.fMask = info->fMask;
        wide.lpVerb = info->lpVerb ? verb.c_str() : nullptr; wide.lpFile = info->lpFile ? file.c_str() : nullptr;
        wide.lpParameters = info->lpParameters ? parameters.c_str() : nullptr;
        wide.lpDirectory = info->lpDirectory ? directory.c_str() : nullptr;
        return NativeBrowseExArguments(result, &wide, image, command, request) &&
            WideToAnsiLossless(image, explorer) && WideToAnsiLossless(command, arguments);
    } catch (...) { return false; }
}
}
HINSTANCE FallbackShellExecuteW(pulse::DirectRevealResult result, decltype(&::ShellExecuteW) original_call,
    HWND window, LPCWSTR verb, LPCWSTR file, LPCWSTR parameters, LPCWSTR directory, INT show) noexcept {
    NativeShellError error;
    native_browse::Launch native_fallback;
    browse::Request request;
    std::wstring image, arguments;
    const bool redirect = NativeBrowseArguments(result, verb, file, parameters, directory, image, arguments, request);
    if (!request.path.empty()) native_fallback.Prepare(request);
    SetLastError(error.value);
    const auto answer = original_call(window, redirect ? L"open" : verb, redirect ? image.c_str() : file,
        redirect ? arguments.c_str() : parameters, directory, show);
    error.value = GetLastError();
    native_fallback.Complete(reinterpret_cast<INT_PTR>(answer) > 32);
    return answer;
}
HINSTANCE FallbackShellExecuteA(pulse::DirectRevealResult result, decltype(&::ShellExecuteA) original_call,
    HWND window, LPCSTR verb, LPCSTR file, LPCSTR parameters, LPCSTR directory, INT show) noexcept {
    NativeShellError error;
    native_browse::Launch native_fallback;
    browse::Request request;
    std::string image, arguments;
    const bool redirect = NativeBrowseArgumentsA(result, verb, file, parameters, directory, image, arguments, request);
    if (!request.path.empty()) native_fallback.Prepare(request);
    SetLastError(error.value);
    const auto answer = original_call(window, redirect ? "open" : verb, redirect ? image.c_str() : file,
        redirect ? arguments.c_str() : parameters, directory, show);
    error.value = GetLastError();
    native_fallback.Complete(reinterpret_cast<INT_PTR>(answer) > 32);
    return answer;
}
BOOL FallbackShellExecuteExW(pulse::DirectRevealResult result, decltype(&::ShellExecuteExW) original_call,
    SHELLEXECUTEINFOW* info) noexcept {
    NativeShellError error;
    if (info && info->cbSize == sizeof(*info) &&
        KeepDirectoryAssociation(result,info->fMask,info->lpVerb,info->lpFile,info->lpParameters,info->nShow)) {
        native_browse::Scope bypass;
        SetLastError(error.value);
        const BOOL answer = original_call(info);
        error.value = GetLastError();
        return answer;
    }
    native_browse::Launch native_fallback;
    browse::Request request;
    std::wstring image, arguments;
    const bool redirect = NativeBrowseExArguments(result, info, image, arguments, request);
    if (!redirect && result != pulse::DirectRevealResult::NotHandled && info) {
        DirectShellAction action = DirectShellAction::None;
        std::wstring path;
        if (ResolveDirectShellExecuteExTarget(*info, action, path) &&
            (action == DirectShellAction::OpenFolder || action == DirectShellAction::Reveal)) {
            request = {action == DirectShellAction::Reveal ? browse::Intent::Reveal : browse::Intent::OpenFolder, std::move(path)};
        }
    }
    SHELLEXECUTEINFOW copy{};
    if (redirect) { copy = *info; copy.lpVerb = L"open"; copy.lpFile = image.c_str(); copy.lpParameters = arguments.c_str(); }
    if (!request.path.empty()) native_fallback.Prepare(request);
    SetLastError(error.value);
    const BOOL answer = original_call(redirect ? &copy : info);
    error.value = GetLastError();
    native_fallback.Complete(answer != FALSE);
    if (redirect) { info->hInstApp = copy.hInstApp; info->hProcess = copy.hProcess; }
    return answer;
}
BOOL FallbackShellExecuteExA(pulse::DirectRevealResult result, decltype(&::ShellExecuteExA) original_call,
    SHELLEXECUTEINFOA* info) noexcept {
    NativeShellError error;
    if (info && info->cbSize == sizeof(*info) && KeepDirectoryAssociationA(result,*info)) {
        native_browse::Scope bypass;
        SetLastError(error.value);
        const BOOL answer = original_call(info);
        error.value = GetLastError();
        return answer;
    }
    native_browse::Launch native_fallback;
    browse::Request request;
    std::string image, arguments;
    const bool redirect = NativeBrowseExArgumentsA(result, info, image, arguments, request);
    if (!redirect && result != pulse::DirectRevealResult::NotHandled && info) {
        DirectShellAction action = DirectShellAction::None;
        std::wstring path;
        if (ResolveDirectShellExecuteExATarget(*info, action, path) &&
            (action == DirectShellAction::OpenFolder || action == DirectShellAction::Reveal)) {
            request = {action == DirectShellAction::Reveal ? browse::Intent::Reveal : browse::Intent::OpenFolder, std::move(path)};
        }
    }
    SHELLEXECUTEINFOA copy{};
    if (redirect) { copy = *info; copy.lpVerb = "open"; copy.lpFile = image.c_str(); copy.lpParameters = arguments.c_str(); }
    if (!request.path.empty()) native_fallback.Prepare(request);
    SetLastError(error.value);
    const BOOL answer = original_call(redirect ? &copy : info);
    error.value = GetLastError();
    native_fallback.Complete(answer != FALSE);
    if (redirect) { info->hInstApp = copy.hInstApp; info->hProcess = copy.hProcess; }
    return answer;
}

HRESULT FallbackDirectRevealPidl(decltype(&::SHOpenFolderAndSelectItems) original_call,
    PCIDLIST_ABSOLUTE folder, UINT count, PCUITEMID_CHILD_ARRAY children, DWORD flags) noexcept {
    NativeShellError error;
    native_browse::Launch native_fallback;
    try {
        std::wstring path;
        if (DirectRevealPath(folder, count, children, 0, path)) {
            native_fallback.Prepare({browse::Intent::Reveal, path});
        } else if (count > 1 && folder) {
            path.resize(32768);
            if (SHGetPathFromIDListEx(folder, path.data(), static_cast<DWORD>(path.size()), GPFIDL_DEFAULT)) {
                path.resize(wcslen(path.c_str()));
                native_fallback.Prepare({browse::Intent::OpenFolder, path});
            }
        }
    } catch (...) {}
    SetLastError(error.value);
    const HRESULT result = original_call(folder, count, children, flags);
    error.value = GetLastError();
    native_fallback.Complete(SUCCEEDED(result));
    return result;
}

pulse::DirectRevealResult DefaultDirectRevealSend(const std::wstring& path, DWORD timeout) noexcept {
    try { return explorer_process::SubmitBrowse({browse::Intent::Reveal, path}, timeout); }
    catch (...) { return pulse::DirectRevealResult::Rejected; }
}
pulse::DirectRevealResult DefaultDirectOpenFolderSend(const std::wstring& path, DWORD timeout) noexcept {
    try { return explorer_process::SubmitBrowse({browse::Intent::OpenFolder, path}, timeout); }
    catch (...) { return pulse::DirectRevealResult::Rejected; }
}
namespace {
bool BrowseVerb(const wchar_t* verb) noexcept {
    return !verb || !*verb || _wcsicmp(verb, L"open") == 0 || _wcsicmp(verb, L"explore") == 0;
}
bool ExplicitBrowseIntent(const wchar_t* verb, const wchar_t* file, const wchar_t* parameters,
    const wchar_t* directory) noexcept {
    if (!file || !*file || !BrowseVerb(verb)) return false;
    if (verb && _wcsicmp(verb, L"explore") == 0) return true;
    if (IsSystemExplorerFile(file, directory))
        return parameters && !TrimWhitespace(parameters).empty(); // no-args Explorer may create the desktop shell
    if (StartsWithInsensitive(file, L"shell:") || StartsWithInsensitive(file, L"::{")) return true;
    // A folder/shortcut with extra arguments is still browsing, but unsupported.
    if (parameters && !TrimWhitespace(parameters).empty()) {
        DirectShellAction action = DirectShellAction::None;
        std::wstring path;
        if (ResolveDirectShellTarget(verb, file, nullptr, directory, action, path) ||
            action == DirectShellAction::Unsupported) return true;
    }
    return false;
}
pulse::DirectRevealResult DispatchWide(LPCWSTR verb, LPCWSTR file, LPCWSTR parameters, LPCWSTR directory,
    INT show, DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    if (!BrowseVerb(verb)) return pulse::DirectRevealResult::NotHandled;
    DirectShellAction action = DirectShellAction::None;
    std::wstring path;
    if (!ResolveDirectShellTarget(verb, file, parameters, directory, action, path)) {
        return action == DirectShellAction::Unsupported || ExplicitBrowseIntent(verb, file, parameters, directory)
            ? pulse::DirectRevealResult::Unsupported : pulse::DirectRevealResult::NotHandled;
    }
    if (show == SW_HIDE) return pulse::DirectRevealResult::Unsupported;
    return SendAction(action, path, reveal_sender, open_sender);
}
pulse::DirectRevealResult DispatchExWide(const SHELLEXECUTEINFOW* info,
    DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    if (!info || info->cbSize != sizeof(*info) || !BrowseVerb(info->lpVerb)) return pulse::DirectRevealResult::NotHandled;
    try {
        ExecuteExTarget target;
        if (!target.Read(*info)) return pulse::DirectRevealResult::Unsupported;
        // A normal foreground Process.Start-style open requests a handle if a
        // process is created. Reusing Pulse creates none. Keep bare handle
        // requests and SW_SHOWDEFAULT on the original association path.
        const bool needs_handle = (info->fMask & SEE_MASK_NOCLOSEPROCESS) &&
            !CanReuseFolderWindow(info->fMask, info->nShow, info->lpVerb, info->lpParameters);
        const DWORD target_attributes = needs_handle && target.file && *target.file
            ? GetFileAttributesW(target.file) : INVALID_FILE_ATTRIBUTES;
        if (target_attributes != INVALID_FILE_ATTRIBUTES && (target_attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            DirectShellAction action = DirectShellAction::None;
            std::wstring path;
            if (!ResolveDirectShellTarget(info->lpVerb, target.file, info->lpParameters, target.directory, action, path)) {
                return action == DirectShellAction::Unsupported ||
                        ExplicitBrowseIntent(info->lpVerb, target.file, info->lpParameters, target.directory)
                    ? pulse::DirectRevealResult::Unsupported : pulse::DirectRevealResult::NotHandled;
            }
            return pulse::DirectRevealResult::Unsupported;
        }
        return DispatchWide(info->lpVerb, target.file, info->lpParameters, target.directory, info->nShow, reveal_sender, open_sender);
    } catch (...) { return pulse::DirectRevealResult::Rejected; }
}
}
pulse::DirectRevealResult DispatchDirectRevealPidl(PCIDLIST_ABSOLUTE folder, UINT count,
    PCUITEMID_CHILD_ARRAY children, DWORD flags, DirectRevealSender reveal_sender) noexcept {
    ReentrancyGuard guard;
    if (explorer_process::NativeFallbackActive() || !guard.entered || ShiftHeld()) return pulse::DirectRevealResult::NotHandled;
    std::wstring path;
    return DirectRevealPath(folder, count, children, flags, path)
        ? SendAction(DirectShellAction::Reveal, path, reveal_sender, nullptr)
        : pulse::DirectRevealResult::Unsupported;
}
pulse::DirectRevealResult DispatchDirectShellExecuteW(LPCWSTR verb, LPCWSTR file, LPCWSTR parameters,
    LPCWSTR directory, INT show, DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    ReentrancyGuard guard;
    if (explorer_process::NativeFallbackActive() || !guard.entered || ShiftHeld()) return pulse::DirectRevealResult::NotHandled;
    return DispatchWide(verb, file, parameters, directory, show, reveal_sender, open_sender);
}
pulse::DirectRevealResult DispatchDirectShellExecuteExW(const SHELLEXECUTEINFOW* info,
    DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    ReentrancyGuard guard;
    if (explorer_process::NativeFallbackActive() || !guard.entered || ShiftHeld()) return pulse::DirectRevealResult::NotHandled;
    return DispatchExWide(info, reveal_sender, open_sender);
}
pulse::DirectRevealResult DispatchDirectShellExecuteA(LPCSTR verb, LPCSTR file, LPCSTR parameters,
    LPCSTR directory, INT show, DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    ReentrancyGuard guard;
    if (explorer_process::NativeFallbackActive() || !guard.entered || ShiftHeld()) return pulse::DirectRevealResult::NotHandled;
    try {
        std::wstring wverb, wfile, wparams, wdir;
        if (!AnsiToWide(verb, wverb) || !AnsiToWide(file, wfile) || !AnsiToWide(parameters, wparams) || !AnsiToWide(directory, wdir))
            return pulse::DirectRevealResult::NotHandled;
        return DispatchWide(verb ? wverb.c_str() : nullptr, file ? wfile.c_str() : nullptr,
            parameters ? wparams.c_str() : nullptr, directory ? wdir.c_str() : nullptr, show, reveal_sender, open_sender);
    } catch (...) { return pulse::DirectRevealResult::Rejected; }
}
pulse::DirectRevealResult DispatchDirectShellExecuteExA(const SHELLEXECUTEINFOA* info,
    DirectRevealSender reveal_sender, DirectRevealSender open_sender) noexcept {
    ReentrancyGuard guard;
    if (explorer_process::NativeFallbackActive() || !guard.entered || ShiftHeld() || !info || info->cbSize != sizeof(*info)) return pulse::DirectRevealResult::NotHandled;
    try {
        std::wstring verb, file, params, dir;
        if (!AnsiToWide(info->lpVerb, verb) || !AnsiToWide(info->lpFile, file) ||
            !AnsiToWide(info->lpParameters, params) || !AnsiToWide(info->lpDirectory, dir)) return pulse::DirectRevealResult::NotHandled;
        SHELLEXECUTEINFOW wide{};
        wide.cbSize = sizeof(wide); wide.fMask = info->fMask; wide.nShow = info->nShow;
        wide.lpVerb = info->lpVerb ? verb.c_str() : nullptr;
        wide.lpFile = info->lpFile ? file.c_str() : nullptr;
        wide.lpParameters = info->lpParameters ? params.c_str() : nullptr;
        wide.lpDirectory = info->lpDirectory ? dir.c_str() : nullptr;
        wide.lpIDList = info->lpIDList;
        return DispatchExWide(&wide, reveal_sender, open_sender);
    } catch (...) { return pulse::DirectRevealResult::Rejected; }
}

bool IsDirectRevealHookInstalled() noexcept {
    return installed_flag.load(std::memory_order_acquire);
}

bool IsExplorerProcessHookInstalled() noexcept {
    return installed_flag.load(std::memory_order_acquire) && explorer_process::IsReady();
}

LONG InstallDirectRevealHook(HMODULE owner, DirectRevealGate gate, DirectRevealObserver observer, DirectRevealSender sender, pulse::DirectRevealInstallDiagnostic* diagnostic, DirectRevealSender open_sender) noexcept {
    pulse::DirectRevealInstallDiagnostic local;
    if (!diagnostic) diagnostic = &local;
    *diagnostic = {};
    const auto finish = [&](LONG error) { diagnostic->error = static_cast<DWORD>(error); return error; };
    try {
        std::lock_guard lock(install_mutex);
        diagnostic->stage = 1;
        if (!gate || !owner || !sender) return finish(ERROR_INVALID_PARAMETER);
        observe.store(observer, std::memory_order_release);
        send.store(sender, std::memory_order_release);
        const DirectRevealSender effective_open = open_sender ? open_sender :
            (sender == &DefaultDirectRevealSend ? &DefaultDirectOpenFolderSend : nullptr);
        open_send.store(effective_open, std::memory_order_release);
        if (installed_flag.load(std::memory_order_acquire)) {
            enabled.store(gate, std::memory_order_release);
            (void)explorer_process::Configure(owner, ProcessRouteEnabled);
            return NO_ERROR;
        }
        diagnostic->stage = 2;
        HMODULE pinned = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&Reveal), &pinned) || pinned != owner) return finish(ERROR_INVALID_HANDLE);
        // Missing/untrusted bridge disables only process routing; Shell hooks remain available.
        (void)explorer_process::Configure(owner, ProcessRouteEnabled);
        Threads threads;
        diagnostic->stage = 3;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return finish(static_cast<LONG>(GetLastError()));
        THREADENTRY32 entry{}; entry.dwSize = sizeof(entry);
        BOOL more = Thread32First(snapshot, &entry);
        DWORD error = more ? ERROR_SUCCESS : GetLastError();
        while (more) {
            if (entry.th32OwnerProcessID == GetCurrentProcessId() && entry.th32ThreadID != GetCurrentThreadId()) {
                diagnostic->stage = 4; diagnostic->thread_id = entry.th32ThreadID;
                HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION,
                    FALSE, entry.th32ThreadID);
                if (!thread) { error = GetLastError(); break; }
                try { threads.values.push_back(thread); } catch (...) { CloseHandle(thread); CloseHandle(snapshot); throw; }
            }
            more = Thread32Next(snapshot, &entry);
            if (!more && GetLastError() != ERROR_NO_MORE_FILES) error = GetLastError();
        }
        CloseHandle(snapshot);
        if (error) return finish(static_cast<LONG>(error));
        diagnostic->stage = 5;
        LONG status = DetourTransactionBegin();
        if (status != NO_ERROR) return finish(status);
        diagnostic->stage = 6;
        status = DetourUpdateThread(GetCurrentThread());
        for (HANDLE thread : threads.values) {
            if (status != NO_ERROR) break;
            diagnostic->thread_id = GetThreadId(thread);
            status = DetourUpdateThread(thread);
        }
        if (status == NO_ERROR) { diagnostic->stage = 7; status = DetourAttach(reinterpret_cast<PVOID*>(&original), reinterpret_cast<PVOID>(&Reveal)); }
        if (status == NO_ERROR) { diagnostic->stage = 8; status = DetourAttach(reinterpret_cast<PVOID*>(&original_execute_ex), reinterpret_cast<PVOID>(&ExecuteEx)); }
        if (status == NO_ERROR) { diagnostic->stage = 9; status = DetourAttach(reinterpret_cast<PVOID*>(&original_execute), reinterpret_cast<PVOID>(&Execute)); }
        if (status == NO_ERROR) { diagnostic->stage = 10; status = DetourAttach(reinterpret_cast<PVOID*>(&original_execute_ex_a), reinterpret_cast<PVOID>(&ExecuteExA)); }
        if (status == NO_ERROR) { diagnostic->stage = 11; status = DetourAttach(reinterpret_cast<PVOID*>(&original_execute_a), reinterpret_cast<PVOID>(&ExecuteA)); }
        if (status == NO_ERROR) { diagnostic->stage = 13; status = DetourAttach(reinterpret_cast<PVOID*>(&original_create_process), reinterpret_cast<PVOID>(&CreateExplorerProcess)); }
        if (status == NO_ERROR) { diagnostic->stage = 14; status = DetourAttach(reinterpret_cast<PVOID*>(&original_create_process_a), reinterpret_cast<PVOID>(&CreateExplorerProcessA)); }
        if (status == NO_ERROR) { diagnostic->stage = 12; status = DetourTransactionCommit(); }
        else DetourTransactionAbort();
        if (status == NO_ERROR) { installed_flag.store(true, std::memory_order_release); enabled.store(gate, std::memory_order_release); }
        return finish(status);
    } catch (...) { return finish(ERROR_NOT_ENOUGH_MEMORY); }
}
}
