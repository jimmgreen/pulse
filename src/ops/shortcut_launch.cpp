#include "shortcut_launch.h"
#include "open_item_directory.h"
#include "shell_command.h"

#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <vector>

namespace pulse::ops {
namespace {

std::wstring Expand(const wchar_t* text) {
    if (!text || !*text) return {};
    std::vector<wchar_t> buffer(32768);
    const DWORD length = ExpandEnvironmentStringsW(text, buffer.data(), static_cast<DWORD>(buffer.size()));
    return length > 0 && length <= buffer.size() ? std::wstring(buffer.data()) : std::wstring(text);
}

std::wstring_view Trim(std::wstring_view text) {
    while (!text.empty() && (text.front() == L' ' || text.front() == L'\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == L' ' || text.back() == L'\t')) text.remove_suffix(1);
    return text;
}

Microsoft::WRL::ComPtr<IShellLinkW> LoadShortcut(const std::wstring& lnk_path) {
    Microsoft::WRL::ComPtr<IShellLinkW> link;
    Microsoft::WRL::ComPtr<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) ||
        FAILED(link.As(&file)) || FAILED(file->Load(lnk_path.c_str(), STGM_READ)))
        return {};
    return link;
}

bool LocalPath(std::wstring_view path) {
    return path.size() >= 3 && fs::DriveLetterOf(path) && path[1] == L':' &&
        (path[2] == L'\\' || path[2] == L'/') && !fs::IsRemoteLikeDrive(path);
}

} // namespace

std::wstring ProgramShortcutDirectory(const std::wstring& path) {
    if (path.size() < 4 || !pulse::path::EqualInsensitive(std::wstring_view(path).substr(path.size() - 4), L".lnk"))
        return {};
    const auto plain = pulse::path::StripExtendedPathPrefix(path);
    if (!LocalPath(plain)) return {};
    const auto link = LoadShortcut(plain);
    Microsoft::WRL::ComPtr<IShellLinkDataList> data;
    DWORD flags = 0;
    // An advertised shortcut's raw path can name its icon, not its program.
    if (!link || FAILED(link.As(&data)) || FAILED(data->GetFlags(&flags)) || (flags & SLDF_HAS_DARWINID))
        return {};
    std::vector<wchar_t> raw(32768);
    if (link->GetPath(raw.data(), static_cast<int>(raw.size()), nullptr, SLGP_RAWPATH) != S_OK) return {};
    const auto target = pulse::path::StripExtendedPathPrefix(Expand(raw.data()));
    if (!IsDirectExecutable(target) || !LocalPath(target)) return {};
    const DWORD attributes = GetFileAttributesW(target.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    return OpenItemWorkingDirectory(target);
}

std::wstring ShellOpenWorkingDirectory(const std::wstring& path) {
    auto directory = ProgramShortcutDirectory(path);
    if (!directory.empty()) return directory;
    return OpenItemWorkingDirectory(path);
}

bool ReadShortcutLaunch(const std::wstring& lnk_path, ShortcutLaunch& out) {
    out = {};
    const auto link = LoadShortcut(lnk_path);
    if (!link) return false;
    std::vector<wchar_t> text(32768);
    if (SUCCEEDED(link->GetArguments(text.data(), static_cast<int>(text.size()))))
        out.arguments = Expand(text.data());
    std::fill(text.begin(), text.end(), L'\0');
    if (SUCCEEDED(link->GetWorkingDirectory(text.data(), static_cast<int>(text.size()))))
        out.directory = Expand(text.data());
    Microsoft::WRL::ComPtr<IShellLinkDataList> data;
    DWORD flags = 0;
    out.run_as = SUCCEEDED(link.As(&data)) && SUCCEEDED(data->GetFlags(&flags)) &&
                 (flags & SLDF_RUNAS_USER) != 0;
    return true;
}

std::wstring CombineShortcutArguments(std::wstring_view own, std::wstring_view dropped) {
    own = Trim(own);
    dropped = Trim(dropped);
    std::wstring combined(own);
    if (!combined.empty() && !dropped.empty()) combined += L' ';
    combined += dropped;
    return combined;
}

} // namespace pulse::ops
