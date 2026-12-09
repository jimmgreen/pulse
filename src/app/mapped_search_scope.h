#pragma once
#include "../index/network_index.h"
#include <iterator>
#include <string_view>

namespace pulse::app {

// A saved UNC shard contains UNC rows. Translate only an absolute drive scope
// with a proven SMB target covered by a ready shard. On every ambiguous case,
// keep the original scope (and hence the normal live-walk fallback).
template<class Resolve>
std::wstring NetworkProviderScope(const std::wstring& path,
    const std::vector<index::NetworkRootInfo>& roots, Resolve resolve) {
    if (roots.empty() || path.size() < 3 || path[1] != L':' || path[2] != L'\\' ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'))) return path;
    const wchar_t device[]{path[0], L':', 0};
    wchar_t target[2048]{};
    const auto length = resolve(device, target, static_cast<DWORD>(std::size(target)));
    if (!length || length >= std::size(target)) return path;
    std::wstring_view value(target);
    const auto consume = [&](std::wstring_view prefix) {
        if (value.size() < prefix.size() || CompareStringOrdinal(value.data(), static_cast<int>(prefix.size()),
            prefix.data(), static_cast<int>(prefix.size()), TRUE) != CSTR_EQUAL) return false;
        value.remove_prefix(prefix.size());
        return true;
    };
    if (!consume(L"\\Device\\LanmanRedirector\\") && !consume(L"\\Device\\Mup\\;LanmanRedirector\\")) return path;
    if (value.starts_with(L';')) {
        const auto end = value.find(L'\\');
        if (end == value.npos || end < 4 || value[2] != L':' ||
            CompareStringOrdinal(&path[0], 1, &value[1], 1, TRUE) != CSTR_EQUAL) return path;
        value.remove_prefix(end + 1);
    }
    if (value.empty() || value.front() == L';' || value.back() == L'\\' ||
        value.find(L'\\') == value.npos) return path;
    std::wstring unc = L"\\\\" + std::wstring(value);
    if (path.size() > 3) unc.append(path, 2);
    std::wstring_view components(unc.data() + 2, unc.size() - 2);
    while (!components.empty()) {
        const auto sep = components.find(L'\\');
        const auto component = components.substr(0, sep);
        if (component.empty() || component == L"." || component == L".." ||
            component.find_first_of(L"/:*?") != component.npos) return path;
        if (sep == components.npos) break;
        components.remove_prefix(sep + 1);
    }
    return index::NetworkRootsCover(roots, unc, true) ? unc : path;
}

inline std::wstring NetworkProviderScope(const std::wstring& path, const std::vector<index::NetworkRootInfo>& roots) {
    // Object-manager lookup only: no MPR provider calls or remote filesystem I/O on UI.
    return NetworkProviderScope(path, roots, QueryDosDeviceW);
}
}
