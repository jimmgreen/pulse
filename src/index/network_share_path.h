#pragma once

#include "../fs/wsl_path.h"
#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <windows.h>

namespace pulse::index::network_share {

inline bool StartsWith(std::wstring_view path, std::wstring_view prefix) {
    return path.size() >= prefix.size() && CompareStringOrdinal(path.data(), static_cast<int>(prefix.size()),
        prefix.data(), static_cast<int>(prefix.size()), TRUE) == CSTR_EQUAL;
}

// Parse text from a folder field. Never resolve "..", a drive-relative path,
// or an arbitrary device namespace into a different directory.
inline std::wstring FolderText(std::wstring_view path) {
    while (!path.empty() && path.front() == L' ') path.remove_prefix(1);
    while (!path.empty() && path.back() == L' ') path.remove_suffix(1);
    if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
        path.remove_prefix(1);
        path.remove_suffix(1);
    }
    if (path.size() > 32767 || std::any_of(path.begin(), path.end(), [](wchar_t ch) { return ch < 32; }))
        return {};
    std::wstring text(path);
    std::replace(text.begin(), text.end(), L'/', L'\\');
    if (StartsWith(text, L"\\\\?\\UNC\\")) text.replace(0, 8, L"\\\\");
    return text;
}

inline bool ValidComponents(std::wstring_view path) {
    while (!path.empty()) {
        const auto end = path.find(L'\\');
        const auto part = path.substr(0, end);
        if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
            part.find_first_of(L"/:*?\"<>|") != part.npos ||
            std::any_of(part.begin(), part.end(), [](wchar_t ch) { return ch < 32; })) return false;
        if (end == path.npos) break;
        path.remove_prefix(end + 1);
    }
    return true;
}

inline bool AbsoluteDrive(std::wstring_view path) {
    return path.size() >= 3 && path[1] == L':' && path[2] == L'\\' &&
        ((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) &&
        ValidComponents(path.substr(3));
}

inline std::wstring CanonicalUnc(std::wstring_view path) {
    auto value = FolderText(path);
    if (!value.starts_with(L"\\\\") || fs::IsWslPath(value)) return {};
    while (value.size() > 2 && value.back() == L'\\') value.pop_back();
    const std::wstring_view relative = std::wstring_view(value).substr(2);
    const auto server_end = relative.find(L'\\');
    if (server_end == relative.npos || !ValidComponents(relative) ||
        relative.substr(0, server_end).find_first_of(L" @") != relative.npos) return {};
    const auto tail = relative.substr(server_end + 1);
    const auto share_name = tail.substr(0, tail.find(L'\\'));
    for (const std::wstring_view special : {L"IPC$", L"pipe", L"mailslot"}) {
        if (share_name.size() == special.size() && StartsWith(share_name, special)) return {};
    }
    return value;
}

// Only recognize an explicit LanmanRedirector mapping. QueryDosDeviceW is a
// local object-manager lookup; it neither contacts the server nor calls MPR.
template<class Resolve>
std::wstring ResolveSharePath(std::wstring_view path, Resolve resolve) {
    const auto text = FolderText(path);
    if (!AbsoluteDrive(text)) return CanonicalUnc(path);
    const wchar_t device[]{text.front(), L':', 0};
    wchar_t target[2048]{};
    const auto length = resolve(device, target, static_cast<DWORD>(std::size(target)));
    if (!length || length >= std::size(target)) return {};
    std::wstring_view mapping(target);
    constexpr std::wstring_view lanman = L"\\Device\\LanmanRedirector\\";
    constexpr std::wstring_view mup = L"\\Device\\Mup\\;LanmanRedirector\\";
    if (StartsWith(mapping, lanman)) mapping.remove_prefix(lanman.size());
    else if (StartsWith(mapping, mup)) mapping.remove_prefix(mup.size());
    else return {};
    if (mapping.starts_with(L';')) {
        const auto end = mapping.find(L'\\');
        if (end == mapping.npos || end < 4 || mapping[2] != L':' ||
            CompareStringOrdinal(&mapping[1], 1, device, 1, TRUE) != CSTR_EQUAL) return {};
        mapping.remove_prefix(end + 1);
    }
    if (mapping.empty() || mapping.front() == L';' || !ValidComponents(mapping)) return {};
    auto unc = CanonicalUnc(L"\\\\" + std::wstring(mapping));
    if (unc.empty()) return {};
    if (text.size() > 3) unc.append(text, 2);
    if (unc.back() == L'\\') unc.pop_back();
    if (unc.size() > 32767) return {};
    return unc;
}

inline std::wstring ResolveSharePath(std::wstring_view path) {
    return ResolveSharePath(path, QueryDosDeviceW);
}

} // namespace pulse::index::network_share
