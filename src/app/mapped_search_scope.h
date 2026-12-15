#pragma once
#include "../index/network_index.h"
#include "../index/mounted_scope.h"

namespace pulse::app {

// A saved UNC shard contains UNC rows. Translate only an absolute drive scope
// with a known provider target covered by a ready shard. On every ambiguous case,
// keep the original scope (and hence the normal live-walk fallback).
template<class Resolve>
std::wstring NetworkProviderScope(const std::wstring& path,
    const std::vector<index::NetworkRootInfo>& roots, Resolve resolve) {
    if (roots.empty() || !index::network_share::AbsoluteDrive(path)) return path;
    auto unc = index::mounted::Resolve(path, resolve);
    if (unc.empty()) unc = index::network_share::ResolveSharePath(path, resolve);
    return !unc.empty() && index::NetworkRootsCover(roots, unc, true) ? unc : path;
}

inline std::wstring NetworkProviderScope(const std::wstring& path, const std::vector<index::NetworkRootInfo>& roots) {
    // Object-manager lookup only: no MPR provider calls or remote filesystem I/O on UI.
    return NetworkProviderScope(path, roots, QueryDosDeviceW);
}
}
