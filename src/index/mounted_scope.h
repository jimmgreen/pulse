#pragma once
#include "network_share_path.h"
#include "../fs/drive_kind.h"
#include <cwctype>

// A positive match permits an explicit, user-initiated operation only. Never
// use this as an SMB fallback, for startup probing or for a permanent watch.
namespace pulse::index::mounted {
using View = std::wstring_view;
inline bool Equal(View a, View b) {
    return a.size() == b.size() && network_share::StartsWith(a, b);
}
inline bool WebServer(View server) {
    const auto at = server.find(L'@');
    if (!at || at == server.npos || server[at - 1] == L'.') return false;
    auto suffix = server.substr(at + 1);
    if (Equal(suffix, L"SSL")) return true;
    if (network_share::StartsWith(suffix, L"SSL@")) suffix.remove_prefix(4);
    if (suffix.empty() || suffix.size() > 5) return false;
    unsigned port = 0;
    for (auto ch : suffix) {
        if (ch < L'0' || ch > L'9') return false;
        port = port * 10 + (ch - L'0');
    }
    return port > 0 && port <= 65535;
}
inline bool ExplicitUnc(View path) {
    if (!path.starts_with(L"\\\\") || path.size() > 32767 || path.back() == L'\\') return false;
    const auto rest = path.substr(2);
    const auto sep = rest.find(L'\\');
    if (sep == rest.npos || !network_share::ValidComponents(rest)) return false;
    const auto server = rest.substr(0, sep);
    if (server.find(L' ') != server.npos) return false;
    const auto tail = rest.substr(sep + 1);
    const auto end = tail.find(L'\\');
    const auto share_name = tail.substr(0, end);
    for (View special : {L"IPC$", L"PIPE$", L"pipe", L"mailslot"})
        if (Equal(share_name, special)) return false;
    // A distribution root includes /proc, /sys and other virtual filesystems.
    if (fs::IsWslPath(path)) {
        if (end == tail.npos) return false;
        const auto folder = tail.substr(end + 1);
        const auto top = folder.substr(0, folder.find(L'\\'));
        return top != L"proc" && top != L"sys" && top != L"dev" && top != L"run";
    }
    if (server.find(L'@') != server.npos) return WebServer(server);
    return Equal(share_name, L"DavWWWRoot");
}

// Only fold the Windows part of a case-sensitive provider path.
inline size_t CaseSensitiveFrom(View path) {
    if (!path.starts_with(L"\\\\")) return path.size();
    const auto host = path.find(L'\\', 2);
    if (host == path.npos) return path.size();
    const auto sep = path.find(L'\\', host + 1);
    if (sep == path.npos) return path.size();
    if (fs::IsWslPath(path) || path.substr(2, host - 2).find(L'@') != path.npos ||
        Equal(path.substr(host + 1, sep - host - 1), L"DavWWWRoot")) return sep;
    return path.size();
}
inline bool PathEqual(View a, View b) {
    if (a.size() != b.size()) return false;
    const auto end = CaseSensitiveFrom(a);
    return Equal(a.substr(0, end), b.substr(0, end)) && a.substr(end) == b.substr(end);
}
inline void FoldKey(std::wstring& path) {
    std::transform(path.begin(), path.begin() + static_cast<ptrdiff_t>(CaseSensitiveFrom(path)), path.begin(), towlower);
}

template<class QueryDevice>
inline std::wstring Target(View drive, QueryDevice query) {
    if (!network_share::AbsoluteDrive(drive)) return {};
    const wchar_t name[]{drive[0], L':', 0};
    wchar_t target[2048]{};
    const auto n = query(name, target, static_cast<DWORD>(std::size(target)));
    if (!n || n >= std::size(target)) return {};
    return target;
}
inline std::wstring DeviceKey(View path) {
    if (network_share::AbsoluteDrive(path) && fs::detail::TestMarksRemoteLike(fs::DriveLetterOf(path)))
        return L"\\Device\\Volume{PulseTest}";
    const auto target = Target(path, QueryDosDeviceW);
    return fs::IsUserModeVolumeDevice(target) ? target : std::wstring{};
}

template<class QueryDevice>
inline std::wstring Resolve(View raw, QueryDevice query) {
    auto path = network_share::FolderText(raw);
    if (path.starts_with(L"\\\\")) {
        if (path.size() > 2 && path.back() == L'\\') path.pop_back();
        return ExplicitUnc(path) ? path : std::wstring{};
    }
    const auto target = Target(path, query);
    if (target.empty()) return {};
    if (fs::IsUserModeVolumeDevice(target)) {
        if (path.size() > 3 && path.back() == L'\\') path.pop_back();
        return path;
    }
    // A WebClient mapping must identify its provider and drive. Unknown MUP
    // devices, SUBST, local drives and SMB all keep their existing routes.
    View value(target);
    constexpr View direct = L"\\Device\\WebDavRedirector\\";
    constexpr View mup = L"\\Device\\Mup\\;WebDavRedirector\\";
    if (network_share::StartsWith(value, direct)) value.remove_prefix(direct.size());
    else if (network_share::StartsWith(value, mup)) value.remove_prefix(mup.size());
    else return {};
    if (value.starts_with(L';')) {
        const auto slash = value.find(L'\\');
        if (slash == value.npos || slash < 4 || value[2] != L':' ||
            !Equal(value.substr(1, 1), View(path).substr(0, 1))) return {};
        value.remove_prefix(slash + 1);
    }
    if (value.empty() || value.front() == L';') return {};
    std::wstring unc = L"\\\\" + std::wstring(value);
    if (unc.back() == L'\\') unc.pop_back();
    if (path.size() > 3) unc.append(path, 2);
    if (unc.back() == L'\\') unc.pop_back();
    return ExplicitUnc(unc) ? unc : std::wstring{};
}
inline std::wstring Resolve(View path) {
    auto result = Resolve(path, QueryDosDeviceW);
    if (result.empty() && network_share::AbsoluteDrive(path) && fs::detail::TestMarksRemoteLike(fs::DriveLetterOf(path))) {
        result = path;
        if (result.size() > 3 && result.back() == L'\\') result.pop_back();
    }
    return result;
}
inline bool IsExplicit(View path) {
    return path.starts_with(L"\\\\") ? ExplicitUnc(path) : !DeviceKey(path).empty();
}
} // namespace pulse::index::mounted
